// DesertAsset {"Kind":"Shader","Guid":"1c5c5e400644423694d1fd54df69aa88","Versions":{"SHDR":1},"Dependencies":[]}
Shader "LayeredSurface"
{
    // The two-layer surface template (UE: Landscape Layer Blend / Material Layers): StandardSurface's surface twice,
    // the second set of maps (`Layer*`) weighted by the R channel of `LayerMaskTexture` read in UV0, so a ground made
    // of two materials blended by a painted or computed factor (Blender: a Mix Shader of two Principled BSDFs whose
    // factor is linked) is one material. Like any `Domain Surface` shader it is a Properties block plus ONE surface
    // function, which DShaderParser expands into the (Static|Instanced|Skinned) x (Forward|GBuffer|ShadowDepth)
    // cells; the `.Parallax` cells come from the FIRST layer's height (one Height slot per surface template).

    Domain Surface

    // The relief of the first layer (as StandardSurface): the second layer's relief is not carried — the exporter
    // names it in the import's `Approximated` list.
    Height Height Channel(R) Transform(UVTiling, UVOffset, UVRotation) Scale(HeightScale) Center(HeightCenter)

    // THE IMPORT CONTRACT (see StandardSurface). This template takes a source material only when the source states
    // it is layered (SourceMaterialKey::kLayered, Editor/Import/SourceScene.hpp) — the Blender reader states it for a
    // Mix Shader of two Principled BSDFs with a linked factor — and then over StandardSurface, because it requires
    // more (1 > 0). The first layer arrives under StandardSurface's `blender.*` keys, the second under the same keys
    // in `blender.layer.*`, the factor baked by Blender into `blender.layerMask`.
    Import
    {
        Requires "source.layered"
        "blender.BaseColor"             -> AlbedoColor
        "blender.BaseColor"             -> AlbedoTexture
        "blender.Metallic"              -> MetallicFactor
        "blender.Metallic"              -> OrmTexture.b
        "blender.Roughness"             -> RoughnessFactor
        "blender.Roughness"             -> OrmTexture.g
        "blender.Normal"                -> NormalTexture
        "blender.NormalStrength"        -> NormalScale
        "blender.Emission"              -> EmissiveColor
        "blender.Emission"              -> EmissiveTexture
        "blender.EmissionStrength"      -> EmissiveIntensity
        "blender.uvScale"               -> UVTiling
        "blender.uvOffset"              -> UVOffset
        "blender.Height"                -> Height
        "blender.HeightScaleCm"         -> HeightScale
        "blender.HeightCenter"          -> HeightCenter
        "blender.layer.BaseColor"       -> LayerAlbedoColor
        "blender.layer.BaseColor"       -> LayerAlbedoTexture
        "blender.layer.Metallic"        -> LayerMetallicFactor
        "blender.layer.Metallic"        -> LayerOrmTexture.b
        "blender.layer.Roughness"       -> LayerRoughnessFactor
        "blender.layer.Roughness"       -> LayerOrmTexture.g
        "blender.layer.Normal"          -> LayerNormalTexture
        "blender.layer.NormalStrength"  -> LayerNormalScale
        "blender.layer.uvScale"         -> LayerUVTiling
        "blender.layer.uvOffset"        -> LayerUVOffset
        "blender.layerMask"             -> LayerMaskTexture
    }

    // StandardSurface's Properties (the first layer, the emission, the shadows, the height) plus the second layer's.
    Properties Binding(2)
    {
        Color       AlbedoColor ("Albedo", Category("Surface")) = (1, 1, 1, 1)
        Float       MetallicFactor ("Metallic", Range(0,1), Category("Surface")) = 0
        Float       RoughnessFactor ("Roughness", Range(0,1), Category("Surface")) = 0.5
        // The strength of both layers' ORM R (one home, SurfaceResolveORM): 1 takes the map as is, 0 ignores it.
        Float       AOStrength ("Ambient Occlusion", Range(0,1), Category("Surface")) = 1
        Color       EmissiveColor ("Emissive", Category("Surface")) = (0, 0, 0, 1)
        Float       EmissiveIntensity ("Emissive Intensity", Range(0,100), Category("Surface")) = 1
        Vec2        UVTiling ("UV Tiling", Category("Surface")) = (1, 1)
        Vec2        UVOffset ("UV Offset", Category("Surface")) = (0, 0)
        Float       UVRotation ("UV Rotation", Range(-3.14159,3.14159), Category("Surface")) = 0
        Float       NormalScale ("Normal Scale", Range(0,4), Category("Surface")) = 1
        Float       ReceiveSunShadows ("Receive Sun Shadows", Range(0,1), Category("Shadows")) = 1
        Float       ReceiveDecals ("Receive Decals", Range(0,1), Category("Decals")) = 1
        Float       HeightScale ("Height Scale (cm)", Range(0,50), Category("Height")) = 2
        Float       HeightCenter ("Height Center", Range(0,1), Category("Height")) = 1
        Color       LayerAlbedoColor ("Layer Albedo", Category("Layer")) = (1, 1, 1, 1)
        Float       LayerMetallicFactor ("Layer Metallic", Range(0,1), Category("Layer")) = 0
        Float       LayerRoughnessFactor ("Layer Roughness", Range(0,1), Category("Layer")) = 0.5
        Float       LayerNormalScale ("Layer Normal Scale", Range(0,4), Category("Layer")) = 1
        Vec2        LayerUVTiling ("Layer UV Tiling", Category("Layer")) = (1, 1)
        Vec2        LayerUVOffset ("Layer UV Offset", Category("Layer")) = (0, 0)
        Texture2D   AlbedoTexture ("Albedo Map", Category("Textures"), Intent(Colour))
        // Not white when empty: see StandardSurface's NormalTexture.
        Texture2D   NormalTexture ("Normal Map", Category("Textures"), Intent(NormalMap)) = "normal"
        // Packed glTF-style: R = occlusion, G = roughness, B = metallic, each multiplying its factor; white when empty.
        Texture2D   OrmTexture ("ORM Map", Category("Textures"), Intent(PackedMasks))
        Texture2D   EmissiveTexture ("Emissive Map", Category("Textures"), Intent(Colour))
        Texture2D   Height ("Height Map", Category("Height"), Intent(Data))
        Texture2D   LayerAlbedoTexture ("Layer Albedo Map", Category("Layer"), Intent(Colour))
        Texture2D   LayerNormalTexture ("Layer Normal Map", Category("Layer"), Intent(NormalMap)) = "normal"
        Texture2D   LayerOrmTexture ("Layer ORM Map", Category("Layer"), Intent(PackedMasks))
        // The second layer's weight in R, over the mesh's UV0 (the factor as the source computed it, 0 = only the
        // first layer, 1 = only the second). An EMPTY slot means no second layer at all: the 1x1 white an empty slot
        // binds is not a weight, so the surface reads the first layer alone rather than the second everywhere.
        Texture2D   LayerMaskTexture ("Layer Mask", Category("Layer"), Intent(Mask))
    }

    Surface
    {

        SurfaceOutput EvaluateSurface( SurfaceInput i )
        {
            vec2 tiling = Material.UVTiling;
            if ( tiling.x <= 0.0 ) tiling.x = 1.0;
            if ( tiling.y <= 0.0 ) tiling.y = 1.0;
            vec2 layerTiling = Material.LayerUVTiling;
            if ( layerTiling.x <= 0.0 ) layerTiling.x = 1.0;
            if ( layerTiling.y <= 0.0 ) layerTiling.y = 1.0;
            SurfaceOutput s = DefaultSurfaceOutput();
            // Parallax first, on the first layer's relief: every later fetch reads the relief point the view ray
            // hits (the base cells return the UV unchanged).
            const vec2 uv = SurfaceParallaxOcclusion(
                 i, SurfaceTransformUV( SurfaceSelectUV( i.UV0, i.UV0, 0 ), Material.UVOffset, tiling,
                                        Material.UVRotation ),
                 s );
            // The same hit point in UV0: the first layer's transform inverted (scale, then rotation by -angle in
            // SurfaceTransformUV's convention, then offset), so the mask and the second layer read where the first does.
            const vec2  d        = uv - Material.UVOffset;
            const float c        = cos( Material.UVRotation );
            const float sn       = sin( Material.UVRotation );
            const vec2  uv0      = vec2( c * d.x - sn * d.y, sn * d.x + c * d.y ) / tiling;
            const vec2  layerUV  = SurfaceTransformUV( uv0, Material.LayerUVOffset, layerTiling, 0.0 );
            const ivec2 maskSize = BindlessTextureExtent( Material.LayerMaskTexture );
            const float weight   = ( maskSize.x > 1 && maskSize.y > 1 )
                                        ? clamp( SurfaceSampleMaterial( Material.LayerMaskTexture, uv0 ).r, 0.0, 1.0 )
                                        : 0.0;

            const vec3 baseColor  = SurfaceBaseColor( Material.AlbedoColor.rgb,
                                                      SurfaceSampleMaterial( Material.AlbedoTexture, uv ).rgb, vec3( 1.0 ) );
            const vec3 layerColor = SurfaceBaseColor( Material.LayerAlbedoColor.rgb,
                                                      SurfaceSampleMaterial( Material.LayerAlbedoTexture, layerUV ).rgb,
                                                      vec3( 1.0 ) );
            s.BaseColor = mix( baseColor, layerColor, weight );

            // Tangent-space normals mixed by the weight and renormalised; an empty normal slot is the flat +Z.
            const ivec2 normalSize      = BindlessTextureExtent( Material.NormalTexture );
            const ivec2 layerNormalSize = BindlessTextureExtent( Material.LayerNormalTexture );
            vec3 normal      = vec3( 0.0, 0.0, 1.0 );
            vec3 layerNormal = vec3( 0.0, 0.0, 1.0 );
            if ( normalSize.x > 1 && normalSize.y > 1 )
                normal = SurfaceScaleTangentNormal( SurfaceSampleTangentNormal( Material.NormalTexture, uv ), Material.NormalScale );
            if ( layerNormalSize.x > 1 && layerNormalSize.y > 1 )
                layerNormal = SurfaceScaleTangentNormal( SurfaceSampleTangentNormal( Material.LayerNormalTexture, layerUV ),
                                                         Material.LayerNormalScale );
            s.Normal = normalize( mix( normal, layerNormal, weight ) );

            const vec3 orm      = SurfaceResolveORM( SurfaceSampleMaterial( Material.OrmTexture, uv ).rgb, Material.AOStrength,
                                                     Material.RoughnessFactor, Material.MetallicFactor );
            const vec3 layerOrm = SurfaceResolveORM( SurfaceSampleMaterial( Material.LayerOrmTexture, layerUV ).rgb,
                                                     Material.AOStrength, Material.LayerRoughnessFactor,
                                                     Material.LayerMetallicFactor );
            const vec3 blended  = mix( orm, layerOrm, weight );
            s.Metallic          = blended.z;
            s.Roughness         = blended.y;
            s.AmbientOcclusion  = blended.x;
            s.Emissive          = SurfaceEmission( SurfaceSampleMaterial( Material.EmissiveTexture, uv ).rgb,
                                                   Material.EmissiveColor.rgb, Material.EmissiveIntensity );
            // The renderer zeroes this row field for objects that must not take the sun's shadow.
            s.ReceiveSunShadows = Material.ReceiveSunShadows;
            s.ReceiveDecals     = Material.ReceiveDecals;
            s.SampledTextureCount = float( int( BindlessTextureExtent( Material.AlbedoTexture ).x > 1 ) + int( normalSize.x > 1 ) +
                                           int( BindlessTextureExtent( Material.OrmTexture ).x > 1 ) +
                                           int( BindlessTextureExtent( Material.EmissiveTexture ).x > 1 ) +
                                           int( BindlessTextureExtent( Material.Height ).x > 1 ) +
                                           int( BindlessTextureExtent( Material.LayerAlbedoTexture ).x > 1 ) +
                                           int( layerNormalSize.x > 1 ) +
                                           int( BindlessTextureExtent( Material.LayerOrmTexture ).x > 1 ) +
                                           int( maskSize.x > 1 ) );
            return s;
        }
    }
}
