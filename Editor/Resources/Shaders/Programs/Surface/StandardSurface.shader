// DesertAsset {"Kind":"Shader","Guid":"4f1cac6af403a010c792d835dd6f7d44","Versions":{"SHDR":1},"Dependencies":[]}
Shader "StandardSurface"
{
    // The standard surface template. Like any `Domain Surface` shader it is a Properties block plus ONE
    // surface function; DShaderParser expands it into the (Static|Instanced|Skinned) x
    // (Forward|GBuffer|ShadowDepth) cells, each the engine's Mesh/Surface vertex-path and pass headers
    // around EvaluateSurface below. MeshShaderFor (Materials/Mesh/MeshVertexPath.cpp) names the cell a
    // mesh pass draws with, as "StandardSurface/<Path>.<Pass>". Its identity is the GUID above, which it
    // kept from StaticMeshLit.shader (the five hand-written lit programs it replaces); the name is a label.
    //
    // The Properties below are the SINGLE source of truth for what a lit material stores: every .demat
    // persists them as generic ShaderParams/ShaderTextures, the same protocol as any DSL shader.

    Domain Surface
    Role StandardSurface
    Default Surface

    // THE SURFACE HEIGHT (Core::Formats::SurfaceHeight, shared with mesh displacement): assigning `Height` draws this
    // template's `.Parallax` cells - parallax occlusion with Pixel Depth Offset and the sun self-shadow
    // (Mesh/Surface/SurfaceParallax.glslh); a material that leaves it empty pays nothing. Same UV transform as the
    // other maps, so the relief lines up with the albedo it belongs to.
    Height Height Channel(R) Transform(UVTiling, UVOffset, UVRotation) Scale(HeightScale) Center(HeightCenter)

    // THE IMPORT CONTRACT (MAT1 adapters): the importer carries a source material as the source's own
    // dictionary and never names a template; this block says which source keys feed which Property here
    // (a texture row may name the source channels it takes, glTF packing roughness in G and metal in B).
    // A key may be both a value and a texture (FBX binds maps to its colour properties): the Property's
    // kind says which half it takes. The DSL parser refuses a row whose Property is not declared below.
    Import
    {
        "gltf.baseColorFactor"          -> AlbedoColor
        "gltf.baseColorTexture"         -> AlbedoTexture
        "gltf.metallicFactor"           -> MetallicFactor
        "gltf.roughnessFactor"          -> RoughnessFactor
        "gltf.metallicRoughnessTexture" -> OrmTexture.gb
        "gltf.normalTexture"            -> NormalTexture
        "gltf.occlusionTexture"         -> OrmTexture.r
        "gltf.occlusionStrength"        -> AOStrength
        "gltf.normalScale"              -> NormalScale
        "gltf.emissiveFactor"           -> EmissiveColor
        "gltf.emissiveTexture"          -> EmissiveTexture
        "gltf.emissiveStrength"         -> EmissiveIntensity
        "gltf.uvOffset"                 -> UVOffset
        "gltf.uvScale"                  -> UVTiling
        "gltf.uvRotation"               -> UVRotation
        "fbx.DiffuseColor"              -> AlbedoColor
        "fbx.DiffuseColor"              -> AlbedoTexture
        "fbx.NormalMap"                 -> NormalTexture
        "fbx.EmissiveColor"             -> EmissiveColor
        "fbx.EmissiveColor"             -> EmissiveTexture
        "fbx.OcclusionRoughnessMetallic" -> MetallicFactor
        "fbx.RoughnessMetallic"         -> MetallicFactor
        "fbx.Metalness"                 -> MetallicFactor
        "fbx.Metalness"                 -> OrmTexture.b
        "fbx.OcclusionRoughnessMetallic" -> RoughnessFactor
        "fbx.RoughnessMetallic"         -> RoughnessFactor
        "fbx.Roughness"                 -> RoughnessFactor
        "fbx.Roughness"                 -> OrmTexture.g
        "fbx.AmbientOcclusion"          -> OrmTexture.r
        "fbx.OcclusionRoughnessMetallic" -> OrmTexture.rgb
        "fbx.RoughnessMetallic"         -> OrmTexture.gb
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
    }

    // ONE parameter layout for every cell (forward, instanced, GBuffer, skinned): the cells share this one
    // Properties block. Glass is its own template (StaticMeshGlass, BlendMode Translucent) with its own row; a cut-out
    // surface is StandardSurfaceMasked (BlendMode Masked), never this one with a threshold parameter.
    Properties Binding(2)
    {
        Color       AlbedoColor ("Albedo", Category("Surface")) = (1, 1, 1, 1)
        Float       MetallicFactor ("Metallic", Range(0,1), Category("Surface")) = 0
        Float       RoughnessFactor ("Roughness", Range(0,1), Category("Surface")) = 0.5
        // UE's Ambient Occlusion input, ONE home: the strength of the ORM map's R (glTF occlusionStrength), applied
        // once in SurfaceResolveORM — 1 takes the map as is, 0 ignores it.
        Float       AOStrength ("Ambient Occlusion", Range(0,1), Category("Surface")) = 1
        Color       EmissiveColor ("Emissive", Category("Surface")) = (0, 0, 0, 1)
        Float       EmissiveIntensity ("Emissive Intensity", Range(0,100), Category("Surface")) = 1
        Vec2        UVTiling ("UV Tiling", Category("Surface")) = (1, 1)
        Vec2        UVOffset ("UV Offset", Category("Surface")) = (0, 0)
        Float       UVRotation ("UV Rotation", Range(-3.14159,3.14159), Category("Surface")) = 0
        Float       NormalScale ("Normal Scale", Range(0,4), Category("Surface")) = 1
        // Material half of the sun-shadow receive decision; the renderer also zeroes it for a mesh whose
        // Receive Shadows toggle is off, so a surface skips the sun shadow when EITHER says so.
        Float       ReceiveSunShadows ("Receive Sun Shadows", Range(0,1), Category("Shadows")) = 1
        Float       ReceiveDecals ("Receive Decals", Range(0,1), Category("Decals")) = 1
        // The relief of `Height`: centimetres between height 0 and height 1, and the height that stays on the mesh
        // surface (1 = the surface is the top, the relief is carved below it - what parallax can show).
        Float       HeightScale ("Height Scale (cm)", Range(0,50), Category("Height")) = 2
        Float       HeightCenter ("Height Center", Range(0,1), Category("Height")) = 1
        Texture2D   AlbedoTexture ("Albedo Map", Category("Textures"), Intent(Colour))
        // The ONE slot whose empty state is not white. A normal map is unpacked with `2*t - 1`, so a
        // white texel decodes to a normalised (1,1,1) — a normal tilted 54 degrees off the surface —
        // whereas (0.5,0.5,1) decodes to +Z, which is what "this surface has no normal detail" means.
        // The fragment stages here, in StaticMeshGBuffer and in StaticMeshLit_Instanced all guard with
        // `textureSize(NormalTexture,0).x > 1` and skip a 1x1, so this changes no pixel today; it is
        // written down so the guard is a fast path rather than the only thing standing between an empty
        // slot and a wrong normal.
        Texture2D   NormalTexture ("Normal Map", Category("Textures"), Intent(NormalMap)) = "normal"
        // Packed glTF-style: R = occlusion, G = roughness, B = metallic, each multiplying its factor; white when empty.
        Texture2D   OrmTexture ("ORM Map", Category("Textures"), Intent(PackedMasks))
        Texture2D   EmissiveTexture ("Emissive Map", Category("Textures"), Intent(Colour))
        // White (the top of the relief) when empty; assigning it selects the parallax cells.
        Texture2D   Height ("Height Map", Category("Height"), Intent(Data))
    }

    // The surface maps: the template declares its own samplers (the cells add no material textures).
    Surface
    {

        SurfaceOutput EvaluateSurface( SurfaceInput i )
        {
            vec2 tiling = Material.UVTiling;
            if ( tiling.x <= 0.0 ) tiling.x = 1.0;
            if ( tiling.y <= 0.0 ) tiling.y = 1.0;
            SurfaceOutput s = DefaultSurfaceOutput();
            // Parallax first: every later fetch reads the relief point the view ray hits (the base cells return
            // the UV unchanged).
            const vec2 uv = SurfaceParallaxOcclusion(
                 i, SurfaceTransformUV( SurfaceSelectUV( i.UV0, i.UV0, 0 ), Material.UVOffset, tiling,
                                        Material.UVRotation ),
                 s );
            s.BaseColor = SurfaceBaseColor( Material.AlbedoColor.rgb,
                                        SurfaceSampleMaterial( Material.AlbedoTexture, uv ).rgb, vec3( 1.0 ) );
            const ivec2 normalSize = BindlessTextureExtent( Material.NormalTexture );
            if ( normalSize.x > 1 && normalSize.y > 1 )
                s.Normal = SurfaceScaleTangentNormal( SurfaceSampleTangentNormal( Material.NormalTexture, uv ), Material.NormalScale );
            const vec3 orm = SurfaceResolveORM( SurfaceSampleMaterial( Material.OrmTexture, uv ).rgb, Material.AOStrength,
                                            Material.RoughnessFactor, Material.MetallicFactor );
            s.Metallic          = orm.z;
            s.Roughness         = orm.y;
            s.AmbientOcclusion  = orm.x;
            s.Emissive          = SurfaceEmission( SurfaceSampleMaterial( Material.EmissiveTexture, uv ).rgb,
                                               Material.EmissiveColor.rgb, Material.EmissiveIntensity );
            // The renderer zeroes this row field for objects that must not take the sun's shadow.
            s.ReceiveSunShadows = Material.ReceiveSunShadows;
            s.ReceiveDecals     = Material.ReceiveDecals;
            s.SampledTextureCount = float( int( BindlessTextureExtent( Material.AlbedoTexture ).x > 1 ) + int( normalSize.x > 1 ) +
                                           int( BindlessTextureExtent( Material.OrmTexture ).x > 1 ) +
                                           int( BindlessTextureExtent( Material.EmissiveTexture ).x > 1 ) +
                                           int( BindlessTextureExtent( Material.Height ).x > 1 ) );
            return s;
        }
    }
}
