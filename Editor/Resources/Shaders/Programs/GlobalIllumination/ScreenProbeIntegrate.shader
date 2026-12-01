// DesertAsset {"Kind":"Shader","Guid":"ad572b5fc8784311a2fcc5a2d28adc9a","Versions":{"SHDR":1},"Dependencies":[]}
// THE SCREEN PROBE GATHER, 4/4 — INTEGRATE (UE ScreenProbeIntegrateCS, LumenScreenProbeGather.usf): one thread per
// G-buffer pixel; the temporal filter that follows it is ScreenProbeTemporal. A simple-diffuse tile interpolates
// the probes at one pixel a 2x2 quad and upsamples depth/normal-aware (HALF-RESOLUTION SIMPLE DIFFUSE).
//   probes    the four uniform probes around the pixel, bilinear x how well each lies on the pixel's plane and
//             faces its normal; a corner that misses takes the best adaptive probe of its tile (SPInterpolate, UE
//             CalculateUpsampleInterpolationWeights). The placement put an adaptive probe wherever this test
//             failed, so only a pixel past the adaptive budget finds none: the same workgroup reads the world
//             radiance cache for it after its covered pixels (THE UNCOVERED PIXELS);
//   diffuse   the probes' irradiance SH at the pixel's bent normal times its short-range AO (already / pi; UE
//             ScreenProbeIntegrateCS with SHORT_RANGE_AO - here the permutation SP_SHORT_RANGE_AO - reading the
//             ScreenProbeShortRangeAO pass's target, this frame's AO blended with the view's AO history): the
//             occluders closer than the probes, which the scalar SSAO misses on thin leaf cards;
//   specular  UE's rough specular (LumenScreenProbeGather.usf ScreenProbeIntegrateCS, the default
//             ROUGH_SPECULAR_ALONG_REFLECTION_DIRECTION 0): the diffuse irradiance above (UE `DiffuseLighting / PI`)
//             lerped toward four visible-GGX samples of the probes' filtered radiance by RoughReflectionsDiffuseLerp
//             (fully the irradiance from roughness MaxRoughnessToEvaluateRoughSpecular = 0.8 up, fully the GGX
//             samples 0.2 below it). It is NOT the probes' radiance along the one mirror direction, which UE turns
//             off because it "samples values below the visible horizon": a direction under the probe's hemisphere
//             reads its horizon texel, the open sky at a crown's edge, and that was every pale fleck on Bistro's
//             bush and every pale-blue linde leaf (FOLIAGE-LOOK-3: the specular knockout removed both, the reflection
//             environment in its place made them brighter). The rough reflections of UE (ScreenProbeGather
//             integrates the specular of surfaces above r.Lumen.Reflections.MaxRoughnessToTrace from the same
//             probes); smoother surfaces read it too until a reflection tracer exists, so no surface reads the sky
//             cube in a closed room. Every GGX sample is weighted by its visibility in the bent cone (UE
//             CalculateSpecularOcclusion with the sample's direction as the reflection), so the short-range AO
//             occludes the rough specular direction by direction, and the irradiance it lerps toward is already
//             occluded;
//   backface  the irradiance (/ pi) from behind the pixel's surface, -N, interpolated from the probes' backface
//             (ScreenProbeFilter) under the same weights, the radiance cache's at -N where no probe holds the pixel:
//             the composite lets it through a two-sided leaf times its SubsurfaceColor (UE
//             TwoSidedFoliageBackfaceDiffuse, DiffuseIndirectComposite's BackfaceDiffuseIndirect);
// Output: diffuse.rgb + .a = the pixel's distance to the camera, specular.rgb, backface.rgb.
Shader "ScreenProbeIntegrate"
{
    Compute
    {
        LocalSize(8, 8, 1);
        #define SP_INTEGRATE_GROUP_THREADS 64u // the LocalSize above
        // THE TEMPORAL FILTER IN THE INTEGRATE (FPS-SP-INTEGRATE; UE ScreenProbeTemporalReprojectionCS reads only the
        // pixel's own integrated value and its packed history taps): a denoised frame's integrate permutations blend
        // each pixel with its reprojected history in the thread that integrated it and write the view's new history
        // set (SPIntegrateWrite), so the three RGBA16F intermediates are neither written nor read again and the
        // separate per-pixel temporal pass (and its async slot) is gone. SP_INTEGRATE_TEMPORAL on the full
        // permutation; the simple-diffuse one takes SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL (one define a program).
        // RESTIR-GI: a denoised frame without the view's history (UE ScreenProbeTemporalReprojectionCS without
        // VALID_HISTORY) runs the same two permutations plus SP_INTEGRATE_NO_HISTORY: the taps and the previous
        // set are not declared - nothing stands in for them - and the new set starts at this frame's value.
#if defined( SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL )
        #define SP_INTEGRATE_SIMPLE_DIFFUSE
        #define SP_INTEGRATE_TEMPORAL
#endif

        #include <Common/GIFrame.glslh>
        #include <Common/ScreenProbes.glslh>
        #include <Common/RadianceCache.glslh>
        #include <Common/ReconstructPosition.glslh>
        #include <Common/MonteCarlo.glslh>

        // UE r.Lumen.ScreenProbeGather.MaxRoughnessToEvaluateRoughSpecular (and ...ForFoliage), both 0.8, and the
        // 0.2 fade of RoughReflectionsDiffuseLerp (LumenScreenProbeTileClassication.ush): at and above 0.8 the
        // rough specular IS the irradiance, below 0.6 it is all GGX samples.
        #define SP_MAX_ROUGHNESS_TO_EVALUATE_ROUGH_SPECULAR 0.8
        #define SP_ROUGH_SPECULAR_FADE_LENGTH 0.2
        // UE NumSpecularSamples, and the floor UE puts under the roughness the probes can answer (a ~2x2
        // footprint).
        #define SP_ROUGH_SPECULAR_SAMPLES 4
        #define SP_ROUGH_SPECULAR_MIN_ROUGHNESS 0.2

        // UE RoughReflectionsDiffuseLerp: the share of the rough specular the irradiance answers.
        float SPRoughSpecularDiffuseLerp( float roughness )
        {
            const float start = SP_MAX_ROUGHNESS_TO_EVALUATE_ROUGH_SPECULAR - SP_ROUGH_SPECULAR_FADE_LENGTH;
            return clamp( ( roughness - start ) / SP_ROUGH_SPECULAR_FADE_LENGTH, 0.0, 1.0 );
        }

        // UE ApproximateConeConeIntersection (DistanceFieldAOShared.ush): the share of cone 0 inside cone 1, both given
        // by their angles, @p between apart.
        float SPApproximateConeConeIntersection( float arc0, float arc1, float between )
        {
            const float difference = abs( arc0 - arc1 );
            return smoothstep( 0.0, 1.0,
                               1.0 - clamp( ( between - difference ) / max( arc0 + arc1 - difference, 1e-4 ), 0.0, 1.0 ) );
        }

        // UE CalculateSpecularOcclusion (LumenScreenProbeGather.usf, SHORT_RANGE_AO): how much of a reflection cone
        // of @p roughness around @p direction the bent normal's unoccluded cone (AO x pi) holds.
        // UE acosFast (FastMath.ush, the one CalculateSpecularOcclusion uses): first-order polynomial x sqrt, max
        // error ~7e-3 rad - inside the cone-cone smoothstep's resolution - for the full acos's longer polynomial,
        // once a GGX sample.
        float SPAcosFast( float x )
        {
            const float a = abs( x );
            const float r = ( -0.156583 * a + 1.5707963 ) * sqrt( 1.0 - a );
            return x >= 0.0 ? r : 3.14159265 - r;
        }

        // The share of SPSpecularOcclusion the AO's open cone lets through at all: 0 below an unoccluded angle of
        // 0.1 rad, where every reflection direction is occluded (the GGX samples are then skipped: their weights
        // would all be 0).
        float SPSpecularOcclusionFade( float ao )
        {
            return clamp( ( ao * 3.14159265 - 0.1 ) / 0.2, 0.0, 1.0 );
        }

        float SPSpecularOcclusion( vec3 bentNormal, float ao, float roughness, vec3 direction )
        {
            const float reflectionCone  = max( roughness, 0.1 ) * 3.14159265;
            const float unoccludedAngle = ao * 3.14159265;
            const float between         = SPAcosFast( clamp( dot( bentNormal, direction ), -1.0, 1.0 ) );
            const float occlusion = SPApproximateConeConeIntersection( reflectionCone, unoccludedAngle, between );
            return mix( 0.0, occlusion, SPSpecularOcclusionFade( ao ) );
        }

        // THE UNCOVERED PIXELS (UE Lumen: the pixels no screen probe covers are shaded apart, not by the lane that
        // missed): a pixel no probe holds (the placement wanted an adaptive probe there and the budget was spent)
        // appends its local index to the group's list (s_UncoveredPixels) and writes nothing; after the covered
        // pixels the group's first lanes take the listed pixels, one each, and read the world radiance cache for
        // them (SPIntegrateUncovered) - packed into the fewest waves, with the tile's short-range AO texels already
        // in shared memory (the same bent normal and AO), in the same dispatch (FPS-SP-SEGMENT: this was a third
        // async pass over the listed tiles, 0.186 ms on FIELD_Barn, that waited for both integrates, reloaded the
        // tile's AO texels and G-buffer, and ran one wave a tile for its masked lanes).
        // FPS-SP-COMPOSITE-WAIT: that list is now the SP_INTEGRATE_UNCOVERED permutation's, a GRAPHICS-queue pass
        // over every tile (ScreenProbeGather.cpp "ScreenProbes: Integrate Uncovered"). Which pixels no probe holds
        // and what the cache answers for them read only the placement's index and probes, the G-buffer, the
        // short-range AO and the world radiance cache - nothing the trace legs or the filter write - so the pass
        // runs while the async queue still traces, instead of at the tail of the integrate the composite waits
        // for (0.765 ms 'RDG Wait .. before Deferred: Composite (Simple Tiles)', scn-1121-182810). The integrate
        // permutations skip those pixels (the same SPInterpolateSlots test, the same total): disjoint pixels, the
        // same values, so the picture is unchanged.

        // INTEGRATION TILE CLASSIFICATION (UE r.Lumen.ScreenProbeGather.IntegrationTileClassification,
        // ScreenProbeTileClassificationMarkCS + BuildListsCS in one pass): an 8x8 tile
        // none of whose pixels evaluates GGX samples (every one at or above the rough-specular cut, or the sky) is
        // SIMPLE DIFFUSE, integrated by the SP_INTEGRATE_SIMPLE_DIFFUSE permutation that has no specular sampling
        // compiled in (its registers, its occupancy); every other tile takes the full permutation. Both dispatch
        // indirectly over their list. ScreenProbeIntegrateTilesUB: the simple tiles from the front, the full ones
        // from the back (x | y << 16 each); ScreenProbeIntegrateArgsUB: the simple dispatch, then the full one,
        // each x, y, z, count (uploaded as 0, 0, 1, 0). A list's dispatch is 2D, SP_INTEGRATE_GROUPS_X groups a
        // row: a 4K frame's 129 600 tiles in one row exceed the 65 535 groups a dimension Vulkan guarantees
        // (maxComputeWorkGroupCount, VUID-VkDispatchIndirectCommand-x-00417). The last row's groups past the
        // count (w) return at once.
        #define SP_INTEGRATE_GROUPS_X 1024u
        #define SP_INTEGRATE_TILES_X ( ( uint( giFrame.screen.x ) + 7u ) / 8u )
        #define SP_INTEGRATE_TILE_COUNT ( SP_INTEGRATE_TILES_X * ( ( uint( giFrame.screen.y ) + 7u ) / 8u ) )
#if defined( SP_INTEGRATE_CLASSIFY )
        ReadBuffer(3) GIFrameUB
        {
            GIFrame giFrame;
        };
        Uniform sampler PointClampSampler;
        Uniform(7) texture2D GBufferBTexture;
        #define GBufferBTexture sampler2D(GBufferBTexture, PointClampSampler)
        Buffer(22) ScreenProbeIntegrateArgsUB
        {
            uint screenProbeIntegrateArgs[];
        };
        Buffer(23) ScreenProbeIntegrateTilesUB
        {
            uint screenProbeIntegrateTiles[];
        };

        // FPS-SP-INTEGRATE-WAIT (UE BuildListsCS: one list append a wave over many tiles, WaveInterlockedAdd): one
        // workgroup classifies SP_CLASSIFY_TILES x SP_CLASSIFY_TILES tiles (32 x 32 pixels, 16 fetches a lane,
        // each fetch the whole group reading one tile's 8 x 8 pixels), compacts them in shared memory and appends
        // each list ONCE: two global atomicAdds per 16 tiles, and the dispatch's atomicMax only from the group
        // whose range opens a row of the grid. Was one group a tile, each with an atomicAdd and two atomicMax on
        // the same three words: ~97 000 same-address atomics on a 1080p frame, serialised at one L2 slice - 0.028
        // ms on an idle GPU, 0.75-0.83 ms beside the async traces or the graphics queue's clouds (FIELD_Barn TURN
        // scn-1121-080838 / -090107 / -115136), the head of the integrate's critical path.
        #define SP_CLASSIFY_TILES 4u
        shared uint s_EvaluatesRoughSpecular; // bit j * SP_CLASSIFY_TILES + i: tile (i, j) has a GGX pixel
        shared uint s_ListCount[2];           // the group's simple / full tiles
        shared uint s_ListBase[2];            // their first slot in each list

        void main()
        {
            if ( gl_LocalInvocationIndex == 0u )
            {
                s_EvaluatesRoughSpecular = 0u;
                s_ListCount[0]           = 0u;
                s_ListCount[1]           = 0u;
            }
            barrier();
            const ivec2 groupTile = ivec2( gl_WorkGroupID.xy ) * int( SP_CLASSIFY_TILES );
            const ivec2 screen    = ivec2( giFrame.screen.xy );
            uint        mask      = 0u;
            for ( uint j = 0u; j < SP_CLASSIFY_TILES; ++j )
            {
                for ( uint i = 0u; i < SP_CLASSIFY_TILES; ++i )
                {
                    const ivec2 pixel = ( groupTile + ivec2( i, j ) ) * 8 + ivec2( gl_LocalInvocationID.xy );
                    if ( any( greaterThanEqual( pixel, screen ) ) )
                        continue;
                    const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
                    if ( dot( gb.xyz, gb.xyz ) > 0.001 && SPRoughSpecularDiffuseLerp( max( gb.a, 0.04 ) ) < 1.0 )
                        mask |= 1u << ( j * SP_CLASSIFY_TILES + i );
                }
            }
            if ( mask != 0u )
                atomicOr( s_EvaluatesRoughSpecular, mask );
            barrier();
            // One lane a tile of the group: its list and its index among the group's tiles of that list.
            const uint  tileIndex = gl_LocalInvocationIndex;
            const ivec2 tile      = groupTile + ivec2( tileIndex % SP_CLASSIFY_TILES, tileIndex / SP_CLASSIFY_TILES );
            const bool  listed    = tileIndex < SP_CLASSIFY_TILES * SP_CLASSIFY_TILES &&
                                all( lessThan( tile * 8, screen ) );
            const uint full  = ( s_EvaluatesRoughSpecular >> min( tileIndex, 31u ) ) & 1u;
            uint       local = 0u;
            if ( listed )
                local = atomicAdd( s_ListCount[full], 1u );
            barrier();
            if ( gl_LocalInvocationIndex < 2u )
            {
                const uint list  = gl_LocalInvocationIndex;
                const uint count = s_ListCount[list];
                const uint args  = list * 4u;
                uint       base  = 0u;
                if ( count != 0u )
                {
                    base       = atomicAdd( screenProbeIntegrateArgs[args + 3u], count );
                    const uint end = base + count; // one past the group's last slot
                    // The 2D grid that covers the list: as wide as the list up to a row (only a range that starts
                    // inside the first row can widen it; the one that holds slot GROUPS_X - 1 sets the full row),
                    // as many rows as it fills (only a range that opens a row can add one: the range holding a
                    // row's first slot writes that row's count).
                    if ( base < SP_INTEGRATE_GROUPS_X )
                        atomicMax( screenProbeIntegrateArgs[args], min( end, SP_INTEGRATE_GROUPS_X ) );
                    if ( base == 0u || ( end - 1u ) / SP_INTEGRATE_GROUPS_X != ( base - 1u ) / SP_INTEGRATE_GROUPS_X )
                        atomicMax( screenProbeIntegrateArgs[args + 1u], ( end - 1u ) / SP_INTEGRATE_GROUPS_X + 1u );
                }
                s_ListBase[list] = base;
            }
            barrier();
            if ( !listed )
                return;
            const uint slot   = s_ListBase[full] + local;
            const uint packed = uint( tile.x ) | ( uint( tile.y ) << 16u );
            if ( full != 0u )
                screenProbeIntegrateTiles[SP_INTEGRATE_TILE_COUNT - 1u - slot] = packed;
            else
                screenProbeIntegrateTiles[slot] = packed;
        }
#else
        // The integrate permutations (simple diffuse, full): the G-buffer, the short-range AO, the probes, the
        // three outputs, and the world radiance cache for the pixels no probe holds (THE UNCOVERED PIXELS above).
        ReadBuffer(0) ScreenProbeParamsUB
        {
            ScreenProbeParams screenProbeParams;
        };
        ReadBuffer(3) GIFrameUB
        {
            GIFrame giFrame;
        };
#if defined( SP_INTEGRATE_UNCOVERED ) || !defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
        // The world radiance cache (the uncovered pass) and the full permutation's filtered probes; the simple-diffuse
        // permutation samples through neither since FPS-SP-COMPOSITE-WAIT, so it declares no linear sampler.
        Uniform sampler LinearClampSampler;
#else
        // The radiance cache's lookups (Common/RadianceCache.glslh) still have to compile here, uncalled: they name
        // the point sampler this permutation declares and samples through for the G-buffer.
        #define LinearClampSampler PointClampSampler
#endif
        Uniform sampler PointClampSampler;
        Uniform(6) texture2D GBufferDepthTexture;
        #define GBufferDepthTexture sampler2D(GBufferDepthTexture, PointClampSampler)
        Uniform(7) texture2D GBufferBTexture;
        #define GBufferBTexture sampler2D(GBufferBTexture, PointClampSampler)
#if defined( SP_INTEGRATE_TEMPORAL )
        // The uncovered pass's three outputs (read at the pixels its mask lists: they take the temporal filter
        // here), the history classification's packed taps (ScreenProbeDisocclusion, this frame), the view's
        // previous set and its new one (SceneViewState ScreenProbeGatherHistory), which the composite reads.
        Uniform(10) texture2D DiffuseIndirect;
        #define DiffuseIndirect sampler2D(DiffuseIndirect, PointClampSampler)
        Uniform(11) texture2D RoughSpecularIndirect; // .a = LightIsMoving (0 at an uncovered pixel)
        #define RoughSpecularIndirect sampler2D(RoughSpecularIndirect, PointClampSampler)
        Uniform(19) texture2D BackfaceDiffuseIndirect;
        #define BackfaceDiffuseIndirect sampler2D(BackfaceDiffuseIndirect, PointClampSampler)
#ifndef SP_INTEGRATE_NO_HISTORY
        Uniform(28) utexture2D ScreenProbeHistoryTaps;
        #define ScreenProbeHistoryTaps usampler2D(ScreenProbeHistoryTaps, PointClampSampler)
        Uniform(29) texture2D DiffuseIndirectHistory;
        Uniform(30) texture2D RoughSpecularIndirectHistory; // .a = the fast-update amount
        Uniform(31) texture2D BackfaceDiffuseIndirectHistory;
        Uniform(32) texture2D HistoryGuide;
#endif
        layout(binding = 33, rgba16f) restrict writeonly uniform image2D NewHistoryDiffuseIndirect;
        layout(binding = 34, rgba16f) restrict writeonly uniform image2D NewHistoryRoughSpecularIndirect;
        layout(binding = 35, rgba16f) restrict writeonly uniform image2D NewHistoryBackfaceDiffuseIndirect;
        layout(binding = 36, rgba16f) restrict writeonly uniform image2D NewHistoryGuide;
#else
        layout(binding = 10, rgba16f) restrict writeonly uniform image2D ScreenProbeDiffuseOutTexture;
        layout(binding = 11, rgba16f) restrict writeonly uniform image2D ScreenProbeSpecularOutTexture;
        layout(binding = 19, rgba16f) restrict writeonly uniform image2D ScreenProbeBackfaceOutTexture;
#endif
#if defined( SP_SHORT_RANGE_AO )
        // SP_SHORT_RANGE_AO: the permutation of a frame whose ShortRangeAO pass ran (ScreenProbeGather::
        // IntegrateProgram); without it nothing here reads the AO and the slot is not declared (SSAO occludes the
        // gather in the composite instead).
        Uniform(20) texture2D ShortRangeAoTexture; // half-res, oct world bent normal + AO (ScreenProbes.glslh)
        #define ShortRangeAoTexture sampler2D(ShortRangeAoTexture, PointClampSampler)
#endif
        ReadBuffer(12) RadianceCacheParamsUB
        {
            RadianceCacheParams radianceCache;
        };
        ReadBuffer(13) RadianceCacheIndirectionUB
        {
            uint radianceCacheIndirection[];
        };
        ReadBuffer(14) RadianceCacheProbesUB
        {
            RadianceCacheProbe radianceCacheProbes[];
        };
        Uniform(15) texture2D RadianceCacheIrradianceTexture;
        #define RadianceCacheIrradianceTexture sampler2D(RadianceCacheIrradianceTexture, LinearClampSampler)
        Uniform(16) texture2D RadianceCacheDepthTexture;
        #define RadianceCacheDepthTexture sampler2D(RadianceCacheDepthTexture, LinearClampSampler)
        // FPS-SP-CHAIN-2: the pixel's shading model - only a model with UE's backface diffuse (two-sided foliage,
        // DesertHasBackfaceDiffuse) reads the backface output (ShadingModelContract.glslh BackIrradiance; the
        // temporal filter's material test keeps a non-foliage history out of a foliage pixel), so only such an
        // uncovered pixel pays the cache's second eight-cell read at -N.
        Uniform(27) utexture2D GBufferShadingWord;
        #define GBufferShadingWord usampler2D(GBufferShadingWord, PointClampSampler)
        #include <Generated/ShadingModels.glslh>
#if defined( SP_INTEGRATE_TEMPORAL )
#if defined( SP_INTEGRATE_NO_HISTORY )
        #define SCREEN_PROBE_FOLIAGE_DECLARED
#else
        #define SCREEN_PROBE_HISTORY_DECLARED
#endif
        #include <Common/ScreenProbeTemporal.glslh>
#endif
        ReadBuffer(1) ScreenProbeIndexUB
        {
            uint screenProbeIndex[];
        };
        ReadBuffer(2) ScreenProbesUB
        {
            ScreenProbe screenProbes[];
        };
#if !defined( SP_INTEGRATE_UNCOVERED )
        // The probes' payload (ScreenProbeFilter) and the classification's lists: the integrate permutations only
        // (the uncovered pass reads none of them: it runs before the filter).
        ReadBuffer(4) ScreenProbeSHUB
        {
            vec4 screenProbeSH[]; // SP_SH_PACKED_VEC4 per probe (ScreenProbes.glslh)
        };
#if !defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
        Uniform(5) texture2D ScreenProbeFilteredTexture; // the GGX samples' radiance: the full permutation only
        #define ScreenProbeFilteredTexture sampler2D(ScreenProbeFilteredTexture, LinearClampSampler)
#endif
        ReadBuffer(17) ScreenProbeBackfaceUB
        {
            vec4 screenProbeBackface[];
        };
        ReadBuffer(21) ScreenProbeMovingUB
        {
            float screenProbeMoving[]; // per probe, the share of its rays that are moving (ScreenProbeFilter)
        };
        ReadBuffer(22) ScreenProbeIntegrateArgsUB
        {
            uint screenProbeIntegrateArgs[]; // the two dispatches' x, y, z, count (the classification above)
        };
        ReadBuffer(23) ScreenProbeIntegrateTilesUB
        {
            uint screenProbeIntegrateTiles[]; // this permutation's tiles (the classification above)
        };
#endif // !SP_INTEGRATE_UNCOVERED
        // THE UNCOVERED MASK: two words an 8x8 tile (row-major over SP_INTEGRATE_TILES_X, bit = the pixel's local
        // index & 31 of word local index >> 5), set where no probe holds the pixel. The uncovered pass writes both
        // words of every tile (no reset); the integrates skip a set pixel, so the two passes split the pixels by
        // one record, never by two evaluations of the same test.
#if defined( SP_INTEGRATE_UNCOVERED )
        Buffer(24) ScreenProbeUncoveredMaskUB
        {
            uint screenProbeUncoveredMask[];
        };
#else
        ReadBuffer(24) ScreenProbeUncoveredMaskUB
        {
            uint screenProbeUncoveredMask[];
        };
#endif
        uint SPUncoveredMaskWord( ivec2 tileOrigin, uint word )
        {
            const uvec2 tile = uvec2( tileOrigin ) / 8u;
            return ( tile.y * SP_INTEGRATE_TILES_X + tile.x ) * 2u + word;
        }

        // THE TILE'S PROBE NEIGHBOURHOOD, LOADED ONCE (SPInterpolate's SP_INTERPOLATE_NEIGHBOURHOOD,
        // ScreenProbes.glslh): an 8x8 tile's pixels interpolate the uniform probes of at most 3x3 uniform tiles
        // (8 pixels span at most two of the jittered SP_DOWNSAMPLE-pixel cells per axis, plus the corner after),
        // and each failed corner scans its tile's adaptive probes. Every pixel read the uniform tile's index
        // entry, then the 32-byte probe, per corner, and two dependent loads per adaptive candidate: up to
        // 4 x SP_ADAPTIVE_PER_TILE (60 at 16 px) on the foliage, where the corners miss. One thread a (tile, slot)
        // loads the ids, counts and probes into groupshared memory here, so the scan reads no buffer. The same
        // values in the same order: the picture is unchanged. 9 x (1 + SP_ADAPTIVE_PER_TILE) x 36 bytes: 5.2 KB at 16 px,
        // 20.7 KB at 32; a 64-pixel layout (83 KB, past the 48 KB a group may hold) reads the buffers as before.
#if SP_DOWNSAMPLE_LOG2 <= 5
        #define SP_INTERPOLATE_NEIGHBOURHOOD
        #define SP_NB_SIDE 3
        #define SP_NB_TILES ( SP_NB_SIDE * SP_NB_SIDE )
        #define SP_NB_SLOTS ( 1u + SP_ADAPTIVE_PER_TILE )
        #define SP_NB_ENTRIES ( uint( SP_NB_TILES ) * SP_NB_SLOTS )
        #define SP_NB_COUNTS ( uint( SP_NB_TILES ) * ( SP_LEVELS - 1u ) )
        shared uint s_NbId[SP_NB_ENTRIES];
        shared vec4 s_NbPosition[SP_NB_ENTRIES];
        shared vec4 s_NbNormal[SP_NB_ENTRIES];
        shared uint s_NbCount[SP_NB_COUNTS];
        // THE UNIFORM PROBES' PAYLOAD, LOADED ONCE (FPS-SP-INTEGRATE, UE ScreenProbeIntegrateCS's tile): every pixel
        // of the tile read its held probes' seven packed SH vec4, backface and moving share from the buffers (36
        // loads a pixel at four probes). The uniform probes - every corner a uniform probe answers, all of them off
        // the foliage - are the neighbourhood's 3x3, loaded here by one thread a word (SP_NB_PAYLOAD_WORDS a tile:
        // the SH, then backface, then moving) and read from shared memory; a corner an adaptive probe answers
        // reads the buffers as before (its 135 slots' payload would be 19 KB a group, a quarter of the occupancy).
        // The same values in the same sums: the picture is unchanged. 1.2 KB.
        // Not the uncovered pass's: it reads no payload.
#if !defined( SP_INTEGRATE_UNCOVERED )
        #define SP_NB_PAYLOAD_WORDS ( SP_SH_PACKED_VEC4 + 2u )
        shared vec4  s_NbUniformSH[uint( SP_NB_TILES ) * SP_SH_PACKED_VEC4];
        shared vec4  s_NbUniformBackface[SP_NB_TILES];
        shared float s_NbUniformMoving[SP_NB_TILES];
#endif
        // The neighbourhood's first uniform tile (SPNeighbourhoodBase): the same for every thread of the group.
        ivec2 g_NbBase;

        uint SPNeighbourTile( ivec2 tile )
        {
            const ivec2 local = tile - g_NbBase;
            return uint( local.y * SP_NB_SIDE + local.x );
        }

        uint SPNeighbourUniform( ivec2 tile )
        {
            return s_NbId[SPNeighbourTile( tile ) * SP_NB_SLOTS];
        }

        uint SPNeighbourCount( ivec2 tile, uint level )
        {
            return s_NbCount[SPNeighbourTile( tile ) * ( SP_LEVELS - 1u ) + level - 1u];
        }

        uint SPNeighbourAdaptive( ivec2 tile, uint slot )
        {
            return s_NbId[SPNeighbourTile( tile ) * SP_NB_SLOTS + slot];
        }

        ScreenProbe SPNeighbourProbe( ivec2 tile, uint slot, uint id )
        {
            const uint  entry = SPNeighbourTile( tile ) * SP_NB_SLOTS + slot;
            ScreenProbe probe;
            probe.position = s_NbPosition[entry];
            probe.normal   = s_NbNormal[entry];
            return probe;
        }
#endif
        #define SCREEN_PROBES_DECLARED
        #include <Common/ScreenProbes.glslh>
        #define RADIANCE_CACHE_INDIRECTION radianceCacheIndirection
        #define RADIANCE_CACHE_PROBES radianceCacheProbes
        #include <Common/RadianceCache.glslh>

        // The short-range AO at @p pixel (world position @p p, @p distance from the camera, shading normal @p n)
        // from its half-resolution target (UE ShortRangeAO.Downsample's upsample in the integrate): the four
        // texels around the pixel, each the AO of the G-buffer pixel it traced this frame, under bilinear weights
        // (by where each traced) times
        //   a PLANE weight - how far the traced pixel lies off this pixel's tangent plane, relative to the
        //     distance: a crown before a wall, a post before the field take nothing of the far side, and the
        //     neighbours on a floor seen at a grazing angle (far apart in depth, all on one plane) all count;
        //   a NORMAL weight - at a wall-floor seam the floor's texel is not the wall's.
        // Each texel's world-space bent normal is carried from its traced pixel's normal onto this one's by the
        // shortest arc (the normal weight keeps the two within a hemisphere), so the full-resolution normal
        // detail stays and no tangent frame enters. No texel of this surface (thin geometry a pixel wide on the
        // frames that trace its neighbour): unoccluded about this pixel's own normal, never another surface's
        // AO; the frame that traces the pixel itself always matches (its own texel, weight 1), the AO history
        // (ScreenProbeShortRangeAO) carries each texel's value between the frames that trace it, and the temporal
        // filter holds the lighting.
        // Shared with the half-resolution path (SPIntegratePixel), which weighs its samples the same way.
        #define SP_SHORT_RANGE_AO_PLANE_TOLERANCE 0.03 // the plane distance, relative, that halves a weight
        // The normal weight: max(dot(n_traced, n), 0) ^ 8, as three squarings (a pow is an exp2 of a log2).
        float SPShortRangeAONormalWeight( float facing )
        {
            const float f2 = facing * facing;
            const float f4 = f2 * f2;
            return f4 * f4;
        }
#if defined( SP_SHORT_RANGE_AO )
        // THE TILE'S TRACED TEXELS, LOADED ONCE (UE ScreenProbeIntegrateCS reads its G-buffer once a pixel): an 8x8
        // tile's pixels upsample from the SP_SR_AO_TILE^2 texels starting at (tile origin - offset) / 2, each with
        // its traced pixel's normal and world position. One thread a texel fetches the AO texel, the traced
        // pixel's normal and depth and reconstructs its position into shared memory, so a pixel's four texels
        // cost no G-buffer fetch and no matrix product (they cost 4 AO + 4 normal + 4 depth fetches and 4 mat4
        // products a pixel before). The same values in the same sums: the picture is unchanged.
        //   x  = the AO texel (w <= 0: no surface; the normal and position are then not loaded);
        //   n  = the traced pixel's normalised G-buffer normal;   p = its world position.
        #define SP_SR_AO_TILE 5
        #define SP_SR_AO_TEXELS ( SP_SR_AO_TILE * SP_SR_AO_TILE )
        shared vec4 s_SRAoSample[SP_SR_AO_TEXELS];
        shared vec3 s_SRAoNormal[SP_SR_AO_TEXELS];
        shared vec3 s_SRAoPosition[SP_SR_AO_TEXELS];

        // The first texel a tile at @p tileOrigin (pixels) upsamples from: floor((origin - offset) / 2), the origin
        // even, the offset 0 or 1. Its pixels' texels at a non-zero bilinear weight span 5 from there; with the
        // offset 1 the tile's last pixel column/row lands on a texel exactly (f = 0) and names a 6th at weight 0,
        // which SPShortRangeAOAt skips before indexing.
        ivec2 SPShortRangeAOTileBase( ivec2 tileOrigin )
        {
            return tileOrigin / 2 - SPShortRangeAOOffset( screenProbeParams.atlas.y );
        }
#endif // SP_SHORT_RANGE_AO

        // Called by every thread of the group in uniform control flow: it holds the barrier, which also publishes
        // SPNeighbourhoodLoad, so the permutation without the AO keeps it.
        void SPShortRangeAOLoadTile( ivec2 tileOrigin )
        {
#if defined( SP_SHORT_RANGE_AO )
            const uint index = gl_LocalInvocationIndex;
            if ( index < uint( SP_SR_AO_TEXELS ) )
            {
                const ivec2 extent   = ivec2( giFrame.screen.xy );
                const ivec2 aoExtent = ( extent + 1 ) / 2;
                const ivec2 offset   = SPShortRangeAOOffset( screenProbeParams.atlas.y );
                const ivec2 local    = ivec2( int( index ) % SP_SR_AO_TILE, int( index ) / SP_SR_AO_TILE );
                const ivec2 texel = clamp( SPShortRangeAOTileBase( tileOrigin ) + local, ivec2( 0 ), aoExtent - 1 );
                const vec4  s     = texelFetch( ShortRangeAoTexture, texel, 0 );
                vec3        nt    = vec3( 0.0 );
                vec3        pt    = vec3( 0.0 );
                if ( s.w > 0.0 )
                {
                    const ivec2 traced = min( texel * 2 + offset, extent - 1 );
                    const vec2  uvt    = ( vec2( traced ) + 0.5 ) * giFrame.screen.zw;
                    nt = normalize( texelFetch( GBufferBTexture, traced, 0 ).xyz );
                    pt = ReconstructWorldPosition( uvt, texelFetch( GBufferDepthTexture, traced, 0 ).r,
                                                   giFrame.invViewProjection );
                }
                s_SRAoSample[index]   = s;
                s_SRAoNormal[index]   = nt;
                s_SRAoPosition[index] = pt;
            }
#endif
            barrier();
        }

#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
        // The neighbourhood's first uniform tile: SPInterpolate's floor((pixel - jitter) / SP_DOWNSAMPLE) of the
        // tile's first pixel; its last pixel's lies at most one further, and its corners one past that.
        ivec2 SPNeighbourhoodBase( ivec2 tileOrigin )
        {
            return ivec2( floor( vec2( tileOrigin - ivec2( SPJitter() ) ) / float( SP_DOWNSAMPLE ) ) );
        }

        // Fills the neighbourhood of the pixel tile at @p tileOrigin. Called by every thread before the barrier of
        // SPShortRangeAOLoadTile, which publishes it. A slot past its level's count keeps SP_INVALID and loads no
        // probe (its index entry is a previous frame's, or never written).
        void SPNeighbourhoodLoad( ivec2 tileOrigin )
        {
            g_NbBase = SPNeighbourhoodBase( tileOrigin );
            for ( uint e = gl_LocalInvocationIndex; e < SP_NB_COUNTS; e += SP_INTEGRATE_GROUP_THREADS )
            {
                const uint  local = e / ( SP_LEVELS - 1u );
                const ivec2 tile  = g_NbBase + ivec2( int( local ) % SP_NB_SIDE, int( local ) / SP_NB_SIDE );
                const uint  level = e % ( SP_LEVELS - 1u ) + 1u;
                uint        count = 0u;
                if ( SPUniformTileInside( tile ) )
                    count = min( screenProbeIndex[SPTileHeader( SPUniformTileIndex( tile ), level )],
                                 SPLevelSlots( level ) );
                s_NbCount[e] = count;
            }
            for ( uint e = gl_LocalInvocationIndex; e < SP_NB_ENTRIES; e += SP_INTEGRATE_GROUP_THREADS )
            {
                const uint  local = e / SP_NB_SLOTS;
                const uint  slot  = e % SP_NB_SLOTS;
                const ivec2 tile  = g_NbBase + ivec2( int( local ) % SP_NB_SIDE, int( local ) / SP_NB_SIDE );
                uint        id    = SP_INVALID;
                if ( slot == 0u )
                    id = SPUniformProbeAt( tile );
                else if ( SPUniformTileInside( tile ) )
                {
                    // The slot's level and its k inside it (SPLevelSlotBase( level ) + k = slot - 1).
                    uint level = 1u;
                    while ( level + 1u < SP_LEVELS && slot - 1u >= SPLevelSlotBase( level + 1u ) )
                        ++level;
                    const uint t     = SPUniformTileIndex( tile );
                    const uint count = min( screenProbeIndex[SPTileHeader( t, level )], SPLevelSlots( level ) );
                    if ( slot - 1u - SPLevelSlotBase( level ) < count )
                        id = screenProbeIndex[SPTileSlot( t, level, slot - 1u - SPLevelSlotBase( level ) )];
                }
                vec4 position = vec4( 0.0 );
                vec4 normal   = vec4( 0.0 );
                if ( id != SP_INVALID )
                {
                    position = screenProbes[id].position;
                    normal   = screenProbes[id].normal;
                }
                s_NbId[e]       = id;
                s_NbPosition[e] = position;
                s_NbNormal[e]   = normal;
            }
#if !defined( SP_INTEGRATE_UNCOVERED )
            for ( uint e = gl_LocalInvocationIndex; e < uint( SP_NB_TILES ) * SP_NB_PAYLOAD_WORDS;
                  e += SP_INTEGRATE_GROUP_THREADS )
            {
                const uint  local = e / SP_NB_PAYLOAD_WORDS;
                const uint  word  = e % SP_NB_PAYLOAD_WORDS;
                const ivec2 tile  = g_NbBase + ivec2( int( local ) % SP_NB_SIDE, int( local ) / SP_NB_SIDE );
                // The slot-0 id of the loop above (the same SPUniformProbeAt), read again: a word's thread is not
                // its entry's, and the entries are published by the same barrier as these words.
                const uint id = SPUniformProbeAt( tile );
                if ( word < SP_SH_PACKED_VEC4 )
                    s_NbUniformSH[local * SP_SH_PACKED_VEC4 + word] =
                         id != SP_INVALID ? screenProbeSH[id * SP_SH_PACKED_VEC4 + word] : vec4( 0.0 );
                else if ( word == SP_SH_PACKED_VEC4 )
                    s_NbUniformBackface[local] = id != SP_INVALID ? screenProbeBackface[id] : vec4( 0.0 );
                else
                    s_NbUniformMoving[local] = id != SP_INVALID ? screenProbeMoving[id] : 0.0;
            }
#endif
        }
#endif

#if defined( SP_SHORT_RANGE_AO )
        // @p tileOrigin: the pixel tile SPShortRangeAOLoadTile loaded.
        void SPShortRangeAOAt( ivec2 pixel, ivec2 tileOrigin, vec3 p, float distance, vec3 n, out vec3 bent,
                               out float ao )
        {
            const ivec2 offset    = SPShortRangeAOOffset( screenProbeParams.atlas.y );
            const vec2  c         = vec2( pixel - offset ) * 0.5;
            const ivec2 b         = ivec2( floor( c ) );
            const vec2  f         = c - vec2( b );
            const ivec2 local     = b - SPShortRangeAOTileBase( tileOrigin );
            const float tolerance = distance * SP_SHORT_RANGE_AO_PLANE_TOLERANCE;
            vec3        bentSum   = vec3( 0.0 );
            float       aoSum     = 0.0;
            float       total     = 0.0;
            for ( int i = 0; i < 4; ++i )
            {
                const vec2 bilinear = mix( 1.0 - f, f, vec2( i & 1, i >> 1 ) );
                // Weight 0 first: it is the only case whose texel lies past the loaded SP_SR_AO_TILE.
                if ( bilinear.x * bilinear.y <= 0.0 )
                    continue;
                const ivec2 at   = local + ivec2( i & 1, i >> 1 );
                const int   slot = at.y * SP_SR_AO_TILE + at.x;
                const vec4  s    = s_SRAoSample[slot];
                if ( s.w <= 0.0 )
                    continue;
                const vec3  nt     = s_SRAoNormal[slot];
                const float facing = dot( nt, n );
                if ( facing <= 0.0 )
                    continue;
                const vec3  pt    = s_SRAoPosition[slot];
                const float plane = abs( dot( pt - p, n ) ) / tolerance;
                const float w     = bilinear.x * bilinear.y * exp2( -plane * plane ) *
                                    SPShortRangeAONormalWeight( facing );
                // Rodrigues' rotation by the shortest arc nt -> n (axis nt x n, cosine facing > 0).
                const vec3 bt   = SPOctDecode( s.xy );
                const vec3 axis = cross( nt, n );
                bentSum += w * ( bt * facing + cross( axis, bt ) + axis * ( dot( axis, bt ) / ( 1.0 + facing ) ) );
                aoSum += w * s.z;
                total += w;
            }
            bent = n;
            ao   = 1.0;
            if ( total > 1e-3 )
            {
                if ( dot( bentSum, bentSum ) > 1e-8 )
                    bent = normalize( bentSum );
                ao = aoSum / total;
            }
        }
#endif // SP_SHORT_RANGE_AO

        // Per pixel, stream and frame (PCG3D, as ScreenProbeTrace's TexelNoise): 96 bits, six 16-bit uniforms
        // (SPPixelNoiseLow / High). @p index below SP_PIXEL_NOISE_STREAMS: each (pixel, index, frame) its own key
        // (the index rode in y as pixel.y * 4 + index, so a pixel's index 8 was the pixel two rows down's index 0).
        // The rough specular needs 1 + 2 x SAMPLES uniforms: the jitter and samples 0..1 from stream 0, samples
        // 2..3 from stream 1 - two hashes a pixel (FPS-SP-INTEGRATE-2; was one a sample plus the jitter's, five,
        // of which the jitter's used 16 of 96 bits).
        #define SP_PIXEL_NOISE_STREAMS 8u
        #if SP_ROUGH_SPECULAR_SAMPLES != 4
        #error "the rough specular's noise layout (SPRoughSpecularNoise) is written for four samples"
        #endif
        uvec3 SPPixelHash( uvec2 pixel, uint index, uint frame )
        {
            uvec3 h = uvec3( pixel.x, pixel.y, frame * SP_PIXEL_NOISE_STREAMS + index ) * 1664525u + 1013904223u;
            h.x += h.y * h.z; h.y += h.z * h.x; h.z += h.x * h.y;
            h ^= h >> 16u;
            h.x += h.y * h.z; h.y += h.z * h.x; h.z += h.x * h.y;
            return h;
        }
        vec3 SPPixelNoiseLow( uvec3 h )
        {
            return vec3( h & 0xFFFFu ) / 65536.0;
        }
        vec3 SPPixelNoiseHigh( uvec3 h )
        {
            return vec3( h >> 16u ) / 65536.0;
        }

        // UE MonteCarlo.ush ImportanceSampleVisibleGGX (Dupuy & Benyoub 2023, spherical caps; isotropic, unbounded):
        // a micro-normal of the GGX lobe of `alpha` seen from tangent-space `v` (z = the shading normal).
        vec3 SPSampleVisibleGGX( vec2 e, float alpha, vec3 v )
        {
            const vec3  vh  = normalize( vec3( alpha * v.xy, v.z ) );
            const float phi = 6.28318530718 * e.x;
            const float z   = mix( 1.0, -vh.z, e.y );
            const float st  = sqrt( clamp( 1.0 - z * z, 0.0, 1.0 ) );
            const vec3  h   = vec3( st * cos( phi ), st * sin( phi ), z ) + vh;
            return normalize( vec3( alpha * h.xy, max( 0.0, h.z ) ) );
        }

        // The probes a pixel interpolates: four per level.
        #define SP_PIXEL_PROBES ( 4u * SP_LEVELS )

        // The irradiance of @p probe at the direction whose SH basis is @p basis (SPSHBasisAll, once per pixel):
        // seven vec4 loads of the packed coefficients (SP_SH_PACKED_VEC4) and one dot, the same sum in the same
        // order as nine per-coefficient evaluations. Each probe's irradiance is clamped before the blend, as before:
        // UE blends the coefficients and clamps once, the same multiply-adds for 27 more live registers, and a
        // probe ringing below zero would then pull its neighbours down.
        // A HELD PROBE (SPInterpolateSlots): its id, and where the tile's neighbourhood holds it - the uniform
        // probe's neighbourhood tile (SP_INVALID: an adaptive probe, its payload read from the buffers) and its
        // entry (s_NbNormal; SP_INVALID without a neighbourhood).
        struct SPHeld
        {
            uint id;
            uint nbTile;
            uint entry;
        };

#if !defined( SP_INTEGRATE_UNCOVERED )
        vec4 SPHeldSH( SPHeld held, uint word )
        {
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            if ( held.nbTile != SP_INVALID )
                return s_NbUniformSH[held.nbTile * SP_SH_PACKED_VEC4 + word];
#endif
            return screenProbeSH[held.id * SP_SH_PACKED_VEC4 + word];
        }

        vec4 SPHeldBackface( SPHeld held )
        {
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            if ( held.nbTile != SP_INVALID )
                return s_NbUniformBackface[held.nbTile];
#endif
            return screenProbeBackface[held.id];
        }

        float SPHeldMoving( SPHeld held )
        {
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            if ( held.nbTile != SP_INVALID )
                return s_NbUniformMoving[held.nbTile];
#endif
            return screenProbeMoving[held.id];
        }

        vec3 ProbeIrradiance( SPHeld held, float basis[9] )
        {
            const vec4 s0 = SPHeldSH( held, 0u );
            const vec4 s1 = SPHeldSH( held, 1u );
            const vec4 s2 = SPHeldSH( held, 2u );
            const vec4 s3 = SPHeldSH( held, 3u );
            const vec4 s4 = SPHeldSH( held, 4u );
            const vec4 s5 = SPHeldSH( held, 5u );
            const vec4 s6 = SPHeldSH( held, 6u );
            vec3       e    = s0.xyz * basis[0];
            e += vec3( s0.w, s1.xy ) * basis[1];
            e += vec3( s1.zw, s2.x ) * basis[2];
            e += s2.yzw * basis[3];
            e += s3.xyz * basis[4];
            e += vec3( s3.w, s4.xy ) * basis[5];
            e += vec3( s4.zw, s5.x ) * basis[6];
            e += s5.yzw * basis[7];
            e += s6.xyz * basis[8];
            return max( e, vec3( 0.0 ) );
        }

#if !defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
        // The probe's normal from the neighbourhood (every held probe has its entry there), not a 32-byte probe
        // load a GGX sample.
        vec3 ProbeRadiance( SPHeld held, vec3 direction )
        {
            const uint probe = held.id;
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            const vec3 normal = s_NbNormal[held.entry].xyz;
#else
            const vec3 normal = screenProbes[probe].normal.xyz;
#endif
            const vec2 o      = SPProbeOct( SPProbeFrame( normal ), direction );
            const vec2 texel  = vec2( SPAtlasOrigin( probe, SP_TILE ) + 1 ) + ( o * 0.5 + 0.5 ) * float( SP_RES );
            return textureLod( ScreenProbeFilteredTexture, texel / vec2( textureSize( ScreenProbeFilteredTexture, 0 ) ), 0.0 ).rgb;
        }
#endif
#endif // !SP_INTEGRATE_UNCOVERED

#if defined( SP_INTEGRATE_UNCOVERED )
        // NO SCREEN PROBE HOLDS THE PIXEL (UE would draw it dark, its weights over max(sum, Epsilon)): it reads the
        // world radiance cache, as the ProbeVolume method does for every pixel (IrradianceFieldGather) - the same
        // cache the probes' own rays end in - and is never black (FOLIAGE-LOOK-2 x1_uncovered: the black leaves).
        // Run by the uncovered pass's second phase (SP_INTEGRATE_UNCOVERED), one lane a listed pixel, with the tile's
        // AO texels in shared memory.
        void SPIntegrateUncovered( ivec2 pixel, ivec2 tileOrigin )
        {
            const vec4  gb       = texelFetch( GBufferBTexture, pixel, 0 );
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const vec3  p        = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                             giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            const vec3  v        = ( giFrame.camera.xyz - p ) / distance;
            const vec3  r        = reflect( -v, n );
            vec3  bent = n;
            float ao   = 1.0;
#if defined( SP_SHORT_RANGE_AO )
            SPShortRangeAOAt( pixel, tileOrigin, p, distance, n, bent, ao );
#endif
            const float roughness   = max( gb.a, 0.04 );
            const float diffuseLerp = SPRoughSpecularDiffuseLerp( roughness );

            vec3       diffuse  = vec3( 0.0 );
            vec3       specular = vec3( 0.0 );
            vec3       backface = vec3( 0.0 );
            vec3       cacheSpecular;
            // From roughness MaxRoughnessToEvaluateRoughSpecular up (diffuseLerp 1) the specular IS the irradiance
            // (the mix below returns `diffuse` exactly): such a pixel skips the cache's eight reads about R.
            const vec4 cache = RadianceCacheIrradianceAtImpl( p, n, v, r, 0.5, diffuseLerp < 1.0, cacheSpecular );
            if ( cache.a > 0.0 )
            {
                // The cache answers the mirror direction only: UE's lerp toward the irradiance holds here too.
                diffuse  = cache.rgb * ao;
                specular = mix( cacheSpecular * SPSpecularOcclusion( bent, ao, roughness, r ), diffuse, diffuseLerp );
            }
            // The backface only where the composite reads it (GBufferShadingWord above); 0 elsewhere, as no model reads it.
            if ( DesertHasBackfaceDiffuse( DesertShadingModelIndex( texelFetch( GBufferShadingWord, pixel, 0 ).rg ) ) )
            {
                const vec4 back = RadianceCacheIrradianceAt( p, -n, v, 0.5 );
                if ( back.a > 0.0 )
                    backface = back.rgb;
            }
            // The specular's alpha (lightIsMoving) 0: no probe holds the pixel (UE: lighting not valid).
            imageStore( ScreenProbeDiffuseOutTexture, pixel, vec4( diffuse, distance ) );
            imageStore( ScreenProbeSpecularOutTexture, pixel, vec4( specular, 0.0 ) );
            imageStore( ScreenProbeBackfaceOutTexture, pixel, vec4( backface, 1.0 ) );
        }

        // THE CHEAP FIRST TEST (FPS-SP-INTEGRATE; UE's tile classification ahead of the costly work): a surface
        // pixel one of whose four UNIFORM corners alone weighs above SP_ADAPTIVE_EPSILON is held - SPInterpolateSlots
        // keeps that corner's weight (it scans no adaptive probe for it) and the other corners only add non-negative
        // weights, so the total passes too. The same corner weight as SPInterpolateSlots' (bilinear x
        // SPProbeWeight of the same uniform probe, read straight from the buffers: no neighbourhood load). True:
        // the pixel may be uncovered, SPPixelUncovered decides; false: it is held (or not a surface), exactly.
        bool SPPixelUncoveredCandidate( ivec2 pixel )
        {
            if ( any( greaterThanEqual( pixel, ivec2( giFrame.screen.xy ) ) ) )
                return false;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
                return false;
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const vec3  p        = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                             giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            const vec2  c        = vec2( pixel - ivec2( SPJitter() ) ) / float( SP_DOWNSAMPLE );
            const ivec2 b        = ivec2( floor( c ) );
            const vec2  f        = c - vec2( b );
            for ( int i = 0; i < 4; ++i )
            {
                const uint id = SPUniformProbeAt( b + ivec2( i & 1, i >> 1 ) );
                if ( id == SP_INVALID )
                    continue;
                const vec2 bilinear = mix( 1.0 - f, f, vec2( i & 1, i >> 1 ) );
                if ( bilinear.x * bilinear.y * SPProbeWeight( screenProbes[id], p, n, distance ) > SP_ADAPTIVE_EPSILON )
                    return false;
            }
            return true;
        }

        // Whether no probe holds @p pixel, a G-buffer surface (SPIntegratePixel's test: the same position, normal,
        // distance and SPInterpolateSlots, the same total against SP_ADAPTIVE_EPSILON).
        bool SPPixelUncovered( ivec2 pixel )
        {
            if ( any( greaterThanEqual( pixel, ivec2( giFrame.screen.xy ) ) ) )
                return false;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
                return false;
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const vec3  p        = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                             giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            uvec4       heldId;
            vec4        heldW;
            uvec4       heldSlot;
            ivec2       heldCorner0;
            SPInterpolateSlots( pixel, p, n, distance, SP_LEVELS, heldId, heldW, heldSlot, heldCorner0 );
            return !( dot( heldW, vec4( 1.0 ) ) >= SP_ADAPTIVE_EPSILON );
        }
#else
        // THE INTEGRATE'S WRITE of an on-screen pixel: its diffuse (distance in .a), rough specular (LightIsMoving in
        // .a) and backface; SPIntegrateWriteSky off the G-buffer's surfaces. Without the temporal filter (a frame
        // not denoised) the three outputs; with it (SP_INTEGRATE_TEMPORAL) ScreenProbeTemporalReprojectionCS's
        // blend, unchanged from the former ScreenProbeTemporal pass: this frame's value with the pixel's
        // reprojected history (the history classification's packed taps) by the frames it holds, capped by the
        // fast-update amount of the moving share; the new set's four texels.
#if defined( SP_INTEGRATE_TEMPORAL )
        void SPIntegrateWrite( ivec2 pixel, vec3 n, vec3 diffuse, float distance, vec3 specular, float lightIsMoving,
                               vec3 backface )
        {
            const bool foliage       = SPPixelIsFoliage( pixel );
            float      frames        = 0.0;
            float      fastUpdateOut = 0.0; // UE OutFastUpdateModeAmount: this frame's amount, kept
#ifndef SP_INTEGRATE_NO_HISTORY
            // UE (VALID_HISTORY): this frame's amount from the moving share, held at least at the history's.
            const SPHistoryTaps taps = SPUnpackHistoryTaps( texelFetch( ScreenProbeHistoryTaps, pixel, 0 ).xy );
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

        void SPIntegrateWriteSky( ivec2 pixel )
        {
            imageStore( NewHistoryDiffuseIndirect, pixel, vec4( 0.0 ) );
            imageStore( NewHistoryRoughSpecularIndirect, pixel, vec4( 0.0 ) );
            imageStore( NewHistoryBackfaceDiffuseIndirect, pixel, vec4( 0.0 ) );
            imageStore( NewHistoryGuide, pixel, vec4( 0.0 ) );
        }

        // A pixel the uncovered pass's mask lists (a surface, on screen): its three outputs, filtered here.
        void SPIntegrateUncoveredTemporal( ivec2 pixel )
        {
            const vec3 n        = normalize( texelFetch( GBufferBTexture, pixel, 0 ).xyz );
            const vec4 diffuse  = texelFetch( DiffuseIndirect, pixel, 0 );
            const vec4 specular = texelFetch( RoughSpecularIndirect, pixel, 0 );
            SPIntegrateWrite( pixel, n, diffuse.rgb, diffuse.a, specular.rgb, specular.a,
                              texelFetch( BackfaceDiffuseIndirect, pixel, 0 ).rgb );
        }
#else
        void SPIntegrateWrite( ivec2 pixel, vec3 n, vec3 diffuse, float distance, vec3 specular, float lightIsMoving,
                               vec3 backface )
        {
            imageStore( ScreenProbeDiffuseOutTexture, pixel, vec4( diffuse, distance ) );
            imageStore( ScreenProbeSpecularOutTexture, pixel, vec4( specular, lightIsMoving ) );
            imageStore( ScreenProbeBackfaceOutTexture, pixel, vec4( backface, 1.0 ) );
        }

        void SPIntegrateWriteSky( ivec2 pixel )
        {
            imageStore( ScreenProbeDiffuseOutTexture, pixel, vec4( 0.0 ) );
            imageStore( ScreenProbeSpecularOutTexture, pixel, vec4( 0.0 ) );
            imageStore( ScreenProbeBackfaceOutTexture, pixel, vec4( 0.0 ) );
        }
#endif

        // The probes that hold the pixel (world position @p p, shading normal @p n, @p distance from the camera)
        // and what they answer at the SH basis @p basis: the weighted sums of their irradiance, moving shares and
        // backface (each over its own total: the diffuse and the moving share over the returned total, the
        // backface already normalised), in the order SPIntegratePixel always summed them. A total below
        // SP_ADAPTIVE_EPSILON: no probe holds the pixel and the sums are zero. @p heldId / @p heldW / @p heldEntry
        // are the held probes the full permutation's GGX samples pick from.
        float SPInterpolateHeld( ivec2 pixel, vec3 p, vec3 n, float distance, float basis[9], out vec3 diffuse,
                                 out float lightIsMoving, out vec3 backface, out uvec4 heldId, out vec4 heldW,
                                 out uvec4 heldEntry )
        {
            diffuse       = vec3( 0.0 );
            lightIsMoving = 0.0;
            backface      = vec3( 0.0 );
            uvec4 heldSlot;
            ivec2 heldCorner0;
            SPInterpolateSlots( pixel, p, n, distance, SP_LEVELS, heldId, heldW, heldSlot, heldCorner0 );
            // The held probes as vectors, each read only at a constant index of an unrolled loop, the GGX samples'
            // pick by selects: no array indexed by a run-time value (a dynamically indexed local array of structs is
            // placed in local memory, a scratch load a GGX sample - FPS-SP-INTEGRATE-2).
            uvec4 heldNbTile = uvec4( SP_INVALID );
            heldEntry        = uvec4( SP_INVALID );
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            for ( int i = 0; i < 4; ++i )
            {
                const uint nbTile = SPNeighbourTile( heldCorner0 + ivec2( i & 1, i >> 1 ) );
                heldNbTile[i]     = heldSlot[i] == 0u ? nbTile : SP_INVALID;
                heldEntry[i]      = nbTile * SP_NB_SLOTS + heldSlot[i];
            }
#endif
            const float total = dot( heldW, vec4( 1.0 ) );
            if ( total < SP_ADAPTIVE_EPSILON )
                return total;
            // One pass over the held probes (was three): the diffuse, the moving share and the backface each in its
            // own sum, each in the same order as before.
            float backTotal = 0.0;
            for ( int i = 0; i < 4; ++i )
                if ( heldW[i] > 0.0 )
                {
                    const SPHeld held = SPHeld( heldId[i], heldNbTile[i], heldEntry[i] );
                    diffuse += heldW[i] * ProbeIrradiance( held, basis );
                    lightIsMoving += heldW[i] * SPHeldMoving( held );
                    const vec4 back = SPHeldBackface( held );
                    backface += heldW[i] * back.a * back.rgb;
                    backTotal += heldW[i] * back.a;
                }
            backface /= max( backTotal, 1e-6 );
            return total;
        }

        // One pixel of the tile at @p tileOrigin from the probes that hold it: writes its three outputs (zero off the
        // G-buffer's surfaces). Not called for a pixel the uncovered mask lists (THE UNCOVERED PIXELS: the uncovered
        // pass wrote it). The simple-diffuse permutation calls it only for a pixel none of the tile's half-resolution
        // samples lies on (HALF-RESOLUTION SIMPLE DIFFUSE below).
        void SPIntegratePixel( ivec2 pixel, ivec2 tileOrigin )
        {
            const vec2 extent = giFrame.screen.xy;
            if ( any( greaterThanEqual( pixel, ivec2( extent ) ) ) )
                return;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
            {
                SPIntegrateWriteSky( pixel );
                return;
            }
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const vec3  p        = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                             giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            const vec3  v        = ( giFrame.camera.xyz - p ) / distance;
            vec3  bent = n;
            float ao   = 1.0;
#if defined( SP_SHORT_RANGE_AO )
            SPShortRangeAOAt( pixel, tileOrigin, p, distance, n, bent, ao );
#endif
            const float roughness   = max( gb.a, 0.04 );
            const float diffuseLerp = SPRoughSpecularDiffuseLerp( roughness );

            vec3 specular = vec3( 0.0 );
            // The probes that hold the pixel and their weights (SPInterpolateHeld): the diffuse reads every one,
            // each GGX sample one of them picked by weight (UE r.Lumen.ScreenProbeGather.StochasticInterpolation) -
            // four radiance fetches a pixel instead of four per probe (Bistro's backlit crown: 7.1 ms of integrate,
            // then a GPU watchdog).
            // UE LightIsMoving (LumenScreenProbeGather.usf:1450-1454): the held probes' moving shares under the
            // diffuse's weights; 0 where no probe holds the pixel (UE: lighting not valid). It rides in the rough
            // specular's alpha, which nothing else reads, to the temporal filter's fast update.
            float basis[9];
            SPSHBasisAll( bent, basis );
            vec3        diffuse;
            float       lightIsMoving;
            vec3        backface;
            uvec4       heldId;
            vec4        heldW;
            uvec4       heldEntry;
            const float total = SPInterpolateHeld( pixel, p, n, distance, basis, diffuse, lightIsMoving, backface,
                                                   heldId, heldW, heldEntry );
            if ( total >= SP_ADAPTIVE_EPSILON )
            {
                diffuse *= ao / total;
                lightIsMoving /= total;
#if defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
                // A simple-diffuse tile: every pixel's rough specular IS its irradiance (diffuseLerp 1).
                specular = diffuse;
#else
                // UE's rough specular samples (ScreenProbeIntegrateCS, Rough-Specular): four VNDF reflections
                // of the view about the shading normal, generated here, after the diffuse, so none of them is held
                // across the interpolation. A shading normal facing away (a normal-mapped or two-sided leaf
                // seen edge-on) samples with |N.V|, UE's BxDF convention (BxDFContext NoV = saturate(abs(NoV))); a
                // sample that leaves below the surface carries nothing, as the GGX integrand's N.L does.
                // A pixel whose AO closes the open cone below 0.1 rad (SPSpecularOcclusionFade 0) weighs every sample
                // 0: it skips them, the same sum (0) as before.
                if ( diffuseLerp < 1.0 && SPSpecularOcclusionFade( ao ) > 0.0 )
                {
                    const mat3  frame = SPProbeFrame( n );
                    vec3        vt    = transpose( frame ) * v;
                    vt.z              = max( abs( vt.z ), 1e-4 );
                    const float alpha = max( roughness, SP_ROUGH_SPECULAR_MIN_ROUGHNESS ) *
                                        max( roughness, SP_ROUGH_SPECULAR_MIN_ROUGHNESS );
                    // The pixel's nine uniforms from two hashes (SPPixelHash): the stratified jitter of the first
                    // coordinate, and a sample's VNDF second coordinate and held-probe pick - independent 16-bit
                    // fields, no two samples sharing one.
                    const uint  frameIndex = screenProbeParams.atlas.y;
                    const uvec3 hash0      = SPPixelHash( uvec2( pixel ), 0u, frameIndex );
                    const uvec3 hash1      = SPPixelHash( uvec2( pixel ), 1u, frameIndex );
                    const vec3  noise0     = SPPixelNoiseLow( hash0 );
                    const vec3  noise1     = SPPixelNoiseHigh( hash0 );
                    const vec3  noise2     = SPPixelNoiseLow( hash1 );
                    const vec3  noise3     = SPPixelNoiseHigh( hash1 );
                    const float jitter     = noise0.x;
                    const vec4  sampleY    = vec4( noise0.y, noise1.x, noise2.x, noise3.x );
                    const vec4  samplePick = vec4( noise0.z, noise1.y, noise2.y, noise3.y );
                    for ( int k = 0; k < SP_ROUGH_SPECULAR_SAMPLES; ++k )
                    {
                        // UE BiasBSDFImportantSample: the second coordinate squeezed 10% toward its middle.
                        vec2 e = vec2( fract( jitter + float( k ) / float( SP_ROUGH_SPECULAR_SAMPLES ) ), sampleY[k] );
                        e.y    = ( e.y - 0.5 ) * 0.9 + 0.5;
                        const vec3 h  = SPSampleVisibleGGX( e, alpha, vt );
                        const vec3 lt = reflect( -vt, h );
                        if ( lt.z <= 0.0 )
                            continue;
                        const vec3  l      = frame * lt;
                        const float weight = SPSpecularOcclusion( bent, ao, roughness, l ) /
                                             float( SP_ROUGH_SPECULAR_SAMPLES );
                        if ( weight <= 0.0 )
                            continue;
                        // The held probe the sample reads, picked by weight: the same probe as the former walk
                        // (the first held whose running weight passes the pick, else the last held), by selects.
                        float pick      = samplePick[k] * total;
                        uint  pickId    = heldId.x;
                        uint  pickEntry = heldEntry.x;
                        bool  picked    = false;
                        for ( int i = 0; i < 4; ++i )
                            if ( !picked && heldW[i] > 0.0 )
                            {
                                pickId    = heldId[i];
                                pickEntry = heldEntry[i];
                                picked    = pick < heldW[i];
                                pick -= heldW[i];
                            }
                        specular += weight * ProbeRadiance( SPHeld( pickId, SP_INVALID, pickEntry ), l );
                    }
                }
                specular = mix( specular, diffuse, diffuseLerp );
#endif
            }
            // Otherwise no probe holds the pixel, which the uncovered pass's mask did not list (its SPPixelUncovered
            // is this test; only a total that rounds across SP_ADAPTIVE_EPSILON in the other pipeline lands here):
            // the outputs stay zero, never an unwritten texel the temporal filter would take into its history.

            SPIntegrateWrite( pixel, n, diffuse, distance, specular, lightIsMoving, backface );
        }

#if defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
        // HALF-RESOLUTION SIMPLE DIFFUSE (FPS-SP-HALFRES-DIFFUSE; UE r.Lumen.ScreenProbeGather.IntegrateDownsampleFactor
        // 2 with its depth/normal-aware upsample): a simple-diffuse tile interpolates the probes - the integrate's
        // whole cost: SPInterpolateSlots' plane and normal tests over every level, four probes' seven SH words, the
        // backface and the moving share - at ONE pixel of each 2x2 quad, the 16 HALF SAMPLES, on the group's first
        // 16 lanes (one wave; the second wave of the 8x8 group issues nothing until the upsample). Each sample is
        // the pixel the short-range AO traced this frame (SPShortRangeAOOffset: the same quad corner, cycling over
        // the four in four frames, so the temporal filter sees every pixel's own interpolation every fourth frame).
        // A sample keeps the UNOCCLUDED irradiance at its bent normal, its backface and moving share, its position
        // and normal. Then every pixel of the tile takes the samples of its bilinear footprint (inside the tile)
        // weighted as the short-range AO's upsample weighs its texels - the PLANE weight (distance off this pixel's
        // tangent plane, relative to the camera distance) times the NORMAL weight (facing ^ 8) - and multiplies by
        // its OWN full-resolution AO: a crown before a wall and a wall-floor seam take nothing across, and the
        // short-range occlusion keeps every pixel's detail. A sample pixel takes only itself (bilinear 1): its
        // result is the full-resolution one. A pixel no sample of its surface reaches (thin geometry under a
        // quad, total weight under SP_HALF_MIN_WEIGHT) integrates itself at full resolution (SPIntegratePixel):
        // never another surface's light. The GGX tiles (the full permutation) stay full resolution: their four
        // visible-GGX samples are per pixel by construction.
        // UE upsamples the integrated irradiance at the low-resolution pixel's own bent normal, as here; the
        // pixel's own SH evaluation would need the four samples' blended 27 coefficients a pixel (as many shared
        // loads as the full-resolution probe reads it replaces) - REMAINDER if the flat-surface diff shows
        // normal-map detail lost.
        #define SP_HALF_SAMPLES 16u
        #define SP_HALF_MIN_WEIGHT 0.01
        shared vec4 s_HalfIrradiance[SP_HALF_SAMPLES]; // rgb: unoccluded irradiance (/ pi); a: 1 = a held surface
        shared vec4 s_HalfBackface[SP_HALF_SAMPLES];   // rgb: backface irradiance; a: the moving share
        shared vec3 s_HalfPosition[SP_HALF_SAMPLES];
        shared vec3 s_HalfNormal[SP_HALF_SAMPLES];

        // The half sample @p index (0..15, row-major over the tile's 4x4 quads) of the tile at @p tileOrigin: its
        // pixel, the traced corner of its quad.
        ivec2 SPHalfSamplePixel( ivec2 tileOrigin, uint index )
        {
            return tileOrigin + ivec2( int( index % 4u ), int( index / 4u ) ) * 2 +
                   SPShortRangeAOOffset( screenProbeParams.atlas.y );
        }

        // Called by the group's first SP_HALF_SAMPLES lanes after SPShortRangeAOLoadTile (the tile's AO texels and
        // probe neighbourhood in shared memory); the mask @p uncoveredWords is the tile's two words.
        void SPHalfSampleIntegrate( ivec2 tileOrigin, uint index, uvec2 uncoveredWords )
        {
            const ivec2 pixel = SPHalfSamplePixel( tileOrigin, index );
            const uint  local = uint( pixel.y - tileOrigin.y ) * 8u + uint( pixel.x - tileOrigin.x );
            vec4        irradiance = vec4( 0.0 );
            vec4        back       = vec4( 0.0 );
            vec3        p          = vec3( 0.0 );
            vec3        n          = vec3( 0.0 );
            const bool  uncovered  = ( uncoveredWords[local >> 5u] & ( 1u << ( local & 31u ) ) ) != 0u;
            if ( !uncovered && all( lessThan( pixel, ivec2( giFrame.screen.xy ) ) ) )
            {
                const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
                if ( dot( gb.xyz, gb.xyz ) > 0.001 )
                {
                    const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
                    p                    = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                                     giFrame.invViewProjection );
                    n                    = normalize( gb.xyz );
                    const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
                    vec3        bent     = n;
                    float       ao       = 1.0;
#if defined( SP_SHORT_RANGE_AO )
                    SPShortRangeAOAt( pixel, tileOrigin, p, distance, n, bent, ao );
#endif
                    float basis[9];
                    SPSHBasisAll( bent, basis );
                    vec3        diffuse;
                    float       lightIsMoving;
                    vec3        backface;
                    uvec4       heldId;
                    vec4        heldW;
                    uvec4       heldEntry;
                    const float total = SPInterpolateHeld( pixel, p, n, distance, basis, diffuse, lightIsMoving,
                                                           backface, heldId, heldW, heldEntry );
                    // A total that rounds under the epsilon (the uncovered pass's test in the other pipeline): no
                    // sample, its pixel integrates itself (SPIntegratePixel writes zeros for it).
                    if ( total >= SP_ADAPTIVE_EPSILON )
                    {
                        irradiance = vec4( diffuse / total, 1.0 );
                        back       = vec4( backface, lightIsMoving / total );
                    }
                }
            }
            s_HalfIrradiance[index] = irradiance;
            s_HalfBackface[index]   = back;
            s_HalfPosition[index]   = p;
            s_HalfNormal[index]     = n;
        }

        // One pixel of a simple-diffuse tile from the half samples (published by a barrier): writes its three
        // outputs. Not called for a pixel the uncovered mask lists.
        void SPHalfUpsamplePixel( ivec2 pixel, ivec2 tileOrigin )
        {
            if ( any( greaterThanEqual( pixel, ivec2( giFrame.screen.xy ) ) ) )
                return;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
            {
                SPIntegrateWriteSky( pixel );
                return;
            }
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const vec3  p        = ReconstructWorldPosition( uv, texelFetch( GBufferDepthTexture, pixel, 0 ).r,
                                                             giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            // The footprint: the samples at quad (b + i), tile-local, bilinear by where the pixel lies between their
            // pixels (2 apart, from the frame's corner); a footprint quad outside the tile is skipped (the tile's
            // own samples only - the other weights renormalise).
            const vec2  c         = vec2( pixel - tileOrigin - SPShortRangeAOOffset( screenProbeParams.atlas.y ) ) *
                                    0.5;
            const ivec2 b         = ivec2( floor( c ) );
            const vec2  f         = c - vec2( b );
            const float tolerance = distance * SP_SHORT_RANGE_AO_PLANE_TOLERANCE;
            vec3        irradiance = vec3( 0.0 );
            vec4        back       = vec4( 0.0 );
            float       total      = 0.0;
            for ( int i = 0; i < 4; ++i )
            {
                const vec2  bilinear = mix( 1.0 - f, f, vec2( i & 1, i >> 1 ) );
                const ivec2 quad     = b + ivec2( i & 1, i >> 1 );
                if ( bilinear.x * bilinear.y <= 0.0 || any( lessThan( quad, ivec2( 0 ) ) ) ||
                     any( greaterThan( quad, ivec2( 3 ) ) ) )
                    continue;
                const uint slot = uint( quad.y ) * 4u + uint( quad.x );
                const vec4 s    = s_HalfIrradiance[slot];
                if ( s.a <= 0.0 )
                    continue;
                const float facing = dot( s_HalfNormal[slot], n );
                if ( facing <= 0.0 )
                    continue;
                const float plane = abs( dot( s_HalfPosition[slot] - p, n ) ) / tolerance;
                const float w = bilinear.x * bilinear.y * exp2( -plane * plane ) * SPShortRangeAONormalWeight( facing );
                irradiance += w * s.rgb;
                back += w * s_HalfBackface[slot];
                total += w;
            }
            if ( total < SP_HALF_MIN_WEIGHT )
            {
                // No sample of this surface reaches the pixel: its own full-resolution integrate.
                SPIntegratePixel( pixel, tileOrigin );
                return;
            }
            vec3  bent = n;
            float ao   = 1.0;
#if defined( SP_SHORT_RANGE_AO )
            SPShortRangeAOAt( pixel, tileOrigin, p, distance, n, bent, ao );
#endif
            const vec3 diffuse = irradiance * ( ao / total );
            back /= total;
            // A simple-diffuse tile: every pixel's rough specular IS its irradiance (diffuseLerp 1).
            SPIntegrateWrite( pixel, n, diffuse, distance, diffuse, back.a, back.rgb );
        }
#endif // SP_INTEGRATE_SIMPLE_DIFFUSE
#endif // SP_INTEGRATE_UNCOVERED (SPPixelUncovered / SPIntegratePixel)

#if defined( SP_INTEGRATE_UNCOVERED )
        // THE UNCOVERED PIXELS above: the group's pixels no probe holds, by local index (LocalSize 8x8).
        shared uint s_UncoveredCount;
        shared uint s_UncoveredPixels[SP_INTEGRATE_GROUP_THREADS];
        shared uint s_UncoveredMask[2];
        // THE UNCOVERED PASS, CLASSIFIED IN THE GROUP (FPS-SP-INTEGRATE; UE classifies its integrate tiles before
        // the costly work): one workgroup per 8x8 tile of the whole extent (a direct dispatch on the graphics
        // queue), in three steps each a tile-uniform branch:
        //   1. every pixel's cheap exact test (SPPixelUncoveredCandidate: its four uniform corners, straight from
        //      the buffers) - nearly every tile ends here, its mask words zero: no probe neighbourhood, no AO
        //      texels, no radiance cache;
        //   2. a tile with a candidate loads its probe neighbourhood and runs SPInterpolateSlots (SPPixelUncovered,
        //      the integrates' own test) for the candidates only;
        //   3. a tile with an uncovered pixel loads its short-range AO texels and reads the world radiance cache
        //      for those pixels, one lane each (SPIntegrateUncovered).
        // Was: every tile loaded its 3x3 neighbourhood (144 probe entries) and its 25 AO texels and ran the full
        // SPInterpolateSlots on all 64 pixels (0.415 ms, FIELD_Barn NG16). The same mask, the same values.
        shared uint s_UncoveredCandidates;

        void main()
        {
            const ivec2 tileOrigin   = ivec2( gl_WorkGroupID.xy ) * 8;
            const ivec2 pixel        = tileOrigin + ivec2( gl_LocalInvocationID.xy );
            if ( gl_LocalInvocationIndex < 2u )
                s_UncoveredMask[gl_LocalInvocationIndex] = 0u;
            if ( gl_LocalInvocationIndex == 0u )
            {
                s_UncoveredCount      = 0u;
                s_UncoveredCandidates = 0u;
            }
            barrier();
            const bool candidate = SPPixelUncoveredCandidate( pixel );
            if ( candidate )
                atomicAdd( s_UncoveredCandidates, 1u );
            barrier();
            if ( s_UncoveredCandidates != 0u )
            {
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
                SPNeighbourhoodLoad( tileOrigin );
                barrier();
#endif
                if ( candidate && SPPixelUncovered( pixel ) )
                {
                    s_UncoveredPixels[atomicAdd( s_UncoveredCount, 1u )] = gl_LocalInvocationIndex;
                    atomicOr( s_UncoveredMask[gl_LocalInvocationIndex >> 5u], 1u << ( gl_LocalInvocationIndex & 31u ) );
                }
                barrier();
            }
            // Both words of every tile, every frame (the integrates skip by them; no reset).
            if ( gl_LocalInvocationIndex < 2u )
                screenProbeUncoveredMask[SPUncoveredMaskWord( tileOrigin, gl_LocalInvocationIndex )] =
                     s_UncoveredMask[gl_LocalInvocationIndex];
            if ( s_UncoveredCount == 0u )
                return;
            SPShortRangeAOLoadTile( tileOrigin );
            // The group's first lanes, one a listed pixel (a pixel's result is its own, whichever lane takes it).
            if ( gl_LocalInvocationIndex < s_UncoveredCount )
            {
                const uint local = s_UncoveredPixels[gl_LocalInvocationIndex];
                SPIntegrateUncovered( tileOrigin + ivec2( int( local % 8u ), int( local / 8u ) ), tileOrigin );
            }
        }
#else
        void main()
        {
#if defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
            // One workgroup per tile of this permutation's list (the classification): the simple tiles from the
            // front, the full ones from the back; the 2D grid's groups past the list's count do nothing.
            const uint listIndex = gl_WorkGroupID.y * SP_INTEGRATE_GROUPS_X + gl_WorkGroupID.x;
            if ( listIndex >= screenProbeIntegrateArgs[3u] )
                return;
            const uint  tile       = screenProbeIntegrateTiles[listIndex];
            const ivec2 tileOrigin = ivec2( tile & 0xFFFFu, tile >> 16u ) * 8;
#else
            const uint listIndex = gl_WorkGroupID.y * SP_INTEGRATE_GROUPS_X + gl_WorkGroupID.x;
            if ( listIndex >= screenProbeIntegrateArgs[7u] )
                return;
            const uint  tile       = screenProbeIntegrateTiles[SP_INTEGRATE_TILE_COUNT - 1u - listIndex];
            const ivec2 tileOrigin = ivec2( tile & 0xFFFFu, tile >> 16u ) * 8;
#endif
            const ivec2 pixel = tileOrigin + ivec2( gl_LocalInvocationID.xy );
            // Without SP_SHORT_RANGE_AO (Scalability GlobalIllumination.ShortRangeAO 0): the shading normal,
            // unoccluded; SSAO occludes the gather in the composite instead. The tile's AO texels load before any
            // pixel's work: the whole group reaches the barriers (the tile is uniform over it; no lane returns before
            // them).
#if defined( SP_INTERPOLATE_NEIGHBOURHOOD )
            // Published by the barrier in SPShortRangeAOLoadTile, which every thread reaches in both permutations.
            SPNeighbourhoodLoad( tileOrigin );
#endif
            SPShortRangeAOLoadTile( tileOrigin );
            const uint word    = gl_LocalInvocationIndex >> 5u;
            const uint bit     = 1u << ( gl_LocalInvocationIndex & 31u );
            const bool covered = ( screenProbeUncoveredMask[SPUncoveredMaskWord( tileOrigin, word )] & bit ) == 0u;
#if defined( SP_INTEGRATE_SIMPLE_DIFFUSE )
            // HALF-RESOLUTION SIMPLE DIFFUSE: the 16 half samples on the first lanes, then every pixel the uncovered
            // pass did not list from them (the barrier is reached by the whole group: the tile is uniform over it).
            if ( gl_LocalInvocationIndex < SP_HALF_SAMPLES )
                SPHalfSampleIntegrate( tileOrigin, gl_LocalInvocationIndex,
                                       uvec2( screenProbeUncoveredMask[SPUncoveredMaskWord( tileOrigin, 0u )],
                                              screenProbeUncoveredMask[SPUncoveredMaskWord( tileOrigin, 1u )] ) );
            barrier();
            if ( covered )
                SPHalfUpsamplePixel( pixel, tileOrigin );
#else
            // A pixel the uncovered pass listed is its: this pass integrates every other one.
            if ( covered )
                SPIntegratePixel( pixel, tileOrigin );
#endif
#if defined( SP_INTEGRATE_TEMPORAL )
            // The uncovered pass's pixels take the temporal filter here: this pass writes the whole new history.
            else
                SPIntegrateUncoveredTemporal( pixel );
#endif
        }
#endif // SP_INTEGRATE_UNCOVERED
#endif // SP_INTEGRATE_CLASSIFY
    }
}
