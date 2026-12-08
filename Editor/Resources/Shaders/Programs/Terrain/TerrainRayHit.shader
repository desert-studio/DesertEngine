// DesertAsset {"Kind":"Shader","Guid":"9d13f93506c941749e97b61bcf80aa15","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TerrainRayHit"
{
    // THE LANDSCAPE'S HIT GROUP (UE: the landscape material's ray tracing hit shaders - a landscape section in the
    // ray tracing scene is shaded by its own material, and its Visibility Mask is the any-hit opacity). Every
    // landscape tile segment's hit record names it (LandscapeRayTracing.hpp kLandscapeRayHitTemplate) with the
    // tile's row (LandscapeRayHitRow, Programs/Terrain/TerrainRayHit.glslh); the frame's hit group table and the
    // ray tracing pipeline address it as "TerrainRayHit/RayTracing.Hit", like a surface template's cell.
    //
    //   closest hit  the ground at the hit into the ray's payload: Common/LandscapeSurface.glslh
    //                EvaluateLandscapeSurface, the statement the G-buffer program shades with - the material's layer
    //                inputs (albedo, normal, ARM roughness, height blend), far tiling and macro variation over the
    //                painted weights - with the row's copy of the material's values and its layer maps through the
    //                bindless table at the ray cone's level; the albedo times the material's Tint, metallic 0 as the
    //                G-buffer writes it, the interpolated vertex normal facing the ray (the raster draws the tile
    //                with Cull None) as the geometric normal; then the world's rain (Programs/Terrain/TerrainRain.glslh,
    //                the raster's own call: film, puddles, ripples at the cone's mip) before the grass's cover, laid
    //                by the blended layer weights over the ground's detail, whose leaf area a puddle buries as the
    //                raster's cover. No lighting: the ray generation lights the
    //                payload. The rain reads the view's WorldParameters and rain occlusion: every ray generation
    //                that traces this table declares them (Common/RayTracingSceneReads.glslh);
    //   any hit      the hole test of the tile's masked segment (the cells that touch a hole): a candidate in a
    //                hole is ignored, the raster's discard (LandscapeTileIsHole). The opaque segment has no hole
    //                and never runs it.
    //
    // No Properties: the row is the tile's, written by the landscape's ray tracing, never an artist's.
    Pass "RayTracing.Hit"
    {
        ClosestHit
        {
            #include <Programs/Terrain/TerrainRayHit.glslh>
            #include <Programs/Terrain/TerrainRain.glslh>
            #include <Generated/ShadingModels.glslh> // the payload's shading word (DesertPackShadingWord)

            void main()
            {
                LandscapeRayHitRowRef row      = LandscapeRayHitRowRef( RayHitRecord.MaterialRow );
                g_LandscapeRayHitRow           = row;
                const TerrainInstance tile     = row.Tile;
                const vec3            position = LandscapeRayHitPosition();
                vec4                  w0;
                vec4                  w1;
                LandscapeRayHitWeights( tile, row.Weightmap, position, w0, w1 );

                // The landscape's vertices are written in world space (identity instance transform); the
                // inverse transpose is applied all the same, as every hit group does.
                const DesertRayHitTriangle t = DesertRayHitFetch();
                vec3 Ng = normalize( ( t.Normal * gl_WorldToObjectEXT ).xyz );
                if ( dot( Ng, gl_WorldRayDirectionEXT ) > 0.0 )
                    Ng = -Ng;
                LandscapeRayHitConeLod( Ng );

                // w0 / w1 leave as the blended weights (LandscapeBlendedWeights), the ones the cover reads.
                const float    viewDistance = distance( position, cameraUB.CameraPos );
                TerrainSurface s = EvaluateLandscapeSurface( tile, row.MaterialValues, position, Ng, viewDistance, w0, w1 );
                s.Albedo *= row.Tint.rgb;
                // The grass layers' understory as the raster lays it (GRASS-DOME), seen along the ray: the same
                // cover at every distance from every origin, by the same blended weights over the same ground
                // detail, so a reflection or a GI ray meets the ground the raster shows. The payload's model is
                // DefaultLit, so the cover's transmitted light is the raster's alone.
                LandscapeGrassCover grass      = LandscapeGrassCoverAt( tile, w0, w1 );
                const vec3          groundMean = grass.Lai > 0.0
                                                     ? LandscapeGroundMeanAlbedo( tile, row.MaterialValues, w0, w1 ) * row.Tint.rgb
                                                     : vec3( 1.0 );
                // The world's rain on the ground (the raster's DesertApplyLandscapeRain, with the row's Porosity):
                // standing water buries the cover's leaf area as it does the raster's cover.
                float metallic      = 0.0;
                float specular      = 0.5;
                float cover         = grass.Lai;
                vec3  unusedThrough = vec3( 0.0 );
                DesertApplyLandscapeRain( s, position, Ng, row.MaterialValues.Weather.x, metallic, specular, cover,
                                          unusedThrough );
                grass.Lai = cover;
                vec3 transmission;
                LandscapeApplyGrassCover( grass, groundMean, -gl_WorldRayDirectionEXT, Ng, s.Albedo, s.N, s.Roughness,
                                          s.AO, transmission );

                payload.HitT      = gl_HitTEXT;
                payload.BaseColor = s.Albedo;
                payload.Metallic  = metallic;
                // The payload carries the roughness already floored, one place per hit group (UE: the hit shader
                // writes the clamped value, its consumers never re-clamp): the floor Pass_RayHit writes with
                // (= kDesertMinRoughness, task/PT-DARK-MIRROR; the merge folds both onto the constant).
                payload.Roughness = max( s.Roughness, 0.04 );
                payload.Emissive  = vec3( 0.0 );
                payload.Normal    = s.N;
                // DefaultLit at the ground's Specular (UE's default 0.5; water's under a puddle), no payload: the
                // model and the values the raster lights it with.
                payload.ShadingWord = DesertPackShadingWord( SHADING_MODEL_INDEX_DEFAULT_LIT, 0.0, specular,
                                                             DesertPayload( 0.0, 0.0, 0.0, 0.0 ) );
                payload.Flags     = gl_HitKindEXT == gl_HitKindFrontFacingTriangleEXT ? kDesertRayPayloadFrontFace : 0u;
                DesertRayHitIdentify();
            }
        }

        AnyHit
        {
            #include <Programs/Terrain/TerrainRayHit.glslh>

            void main()
            {
                LandscapeRayHitRowRef       row  = LandscapeRayHitRowRef( RayHitRecord.MaterialRow );
                const TerrainInstance       tile = row.Tile;
                vec4                        w0;
                vec4                        w1;
                LandscapeRayHitWeights( tile, row.Weightmap, LandscapeRayHitPosition(), w0, w1 );
                if ( LandscapeTileIsHole( tile, w0, w1 ) )
                    ignoreIntersectionEXT;
            }
        }
    }
}
