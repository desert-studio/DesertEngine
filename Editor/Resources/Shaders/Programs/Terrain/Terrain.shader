// DesertAsset {"Kind":"Shader","Guid":"9d6d6db70d7f0b397eac782bfb709efd","Versions":{"SHDR":1},"Dependencies":[]}
Shader "Terrain"
{
    // Data-driven material metadata: the landscape material. The layers' names and weights are the
    // landscape's painted layer infos; what each layer looks like is this material's layer inputs (UE's
    // LandscapeLayerBlend), plus the Tint every layer is multiplied by.

    Domain Terrain
    Role Terrain

    // Binding(1) is what makes these parameters a ROW of the shared `Materials[]` storage buffer, read
    // through `Material` in the fragment stage. The block used to be written out by hand below and was
    // a uniform block per material — one set of values for every terrain in the scene, which is the same
    // defect the graph materials had (Engine/Core/Formats/MaterialParamRow.hpp).
    Properties Binding(1)
    {
        Color       Tint ("Tint") = (1, 1, 1, 1)

        // THE LANDSCAPE MATERIAL (UE's LandscapeLayerBlend inputs): up to eight inputs, one per weight layer the
        // tiles can carry (kLandscapeMaxWeightLayers). Input k names its layer by its LandscapeLayerInfo and is
        // matched to every tile channel painted with that info's LayerName, in any order (UE binds by LayerName
        // too). Each input has its blend type (UE's ELandscapeLayerBlendType: 0 LB_WeightBlend, 1 LB_HeightBlend,
        // 2 LB_AlphaBlend), its maps sampled with world-aligned UVs at its tile size (cm per repeat) and its
        // Tint, and its share of the macro hue rotation (HueVariation: 1 = MacroHueStrength in full, 0 = the
        // layer keeps its own colour, e.g. a stone path); TerrainSurface.glslh. A layer no input names, or whose
        // input has no albedo map, draws its LayerUsageDebugColor, flat.
        Float       FarTilingDistance ("Far Tiling Distance (cm)", Range(100,100000), Category("Layers")) = 3000
        Float       FarTilingScale ("Far Tiling Scale", Range(1,16), Category("Layers")) = 4
        Float       MacroVariationSize ("Macro Variation Size (cm)", Range(100,100000), Category("Layers")) = 6000
        Float       MacroVariationStrength ("Macro Variation Strength", Range(0,1), Category("Layers")) = 0.3
        Float       DetailNormalScale ("Detail Normal Scale (x tile size)", Range(1,64), Category("Layers")) = 1
        Float       DetailNormalStrength ("Detail Normal Strength", Range(0,4), Category("Layers")) = 0
        Float       MacroHueSize ("Macro Hue Size (cm)", Range(100,100000), Category("Layers")) = 6000
        Float       MacroHueStrength ("Macro Hue Strength (radians)", Range(0,1.5), Category("Layers")) = 0
        // The ground's response to the world's rain (Programs/Terrain/TerrainRain.glslh): how much water it soaks up
        // when wet, as a mesh material's engine-owned Porosity (1 = soil, asphalt: darker, glossier).
        Float       Porosity ("Porosity", Range(0,1), Category("Weather")) = 0.8
        // DISPLACEMENT (UE 5.4+ landscape displacement: the material's Displacement output, LandscapeDisplacement.glslh):
        // the layers' blended height moves the ground by (height - Center) x Magnitude along its normal, full up to
        // FadeStart from the camera and gone by FadeEnd. 0 cm = a flat ground; the dicing follows Scalability
        // ViewDistance.DisplacementDicingRate, as mesh displacement does (0 = off).
        Float       DisplacementMagnitude ("Displacement Magnitude (cm)", Range(0,200), Category("Displacement")) = 0
        Float       DisplacementCenter ("Displacement Center", Range(0,1), Category("Displacement")) = 0.5
        Float       DisplacementFadeStart ("Displacement Fade Start (cm)", Range(100,20000), Category("Displacement")) = 1500
        Float       DisplacementFadeEnd ("Displacement Fade End (cm)", Range(200,30000), Category("Displacement")) = 2500
        LandscapeLayerInfo Layer0Layer ("Layer 0 Layer", Category("Layer 0"), Element(Layers, 0))
        Int         Layer0Blend ("Layer 0 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 0")) = 0
        Float       Layer0TileSize ("Layer 0 Tile Size (cm)", Range(10,10000), Category("Layer 0")) = 300
        Color       Layer0Tint ("Layer 0 Tint", Category("Layer 0")) = (1, 1, 1, 1)
        Float       Layer0NormalStrength ("Layer 0 Normal Strength", Range(0,4), Category("Layer 0")) = 1
        Float       Layer0HueVariation ("Layer 0 Hue Variation", Range(0,1), Category("Layer 0")) = 1
        Texture2D   Layer0AlbedoTexture ("Layer 0 Albedo", Category("Layer 0"), Intent(Colour), Element(LayerAlbedoTexture, 0))
        Texture2D   Layer0NormalTexture ("Layer 0 Normal", Category("Layer 0"), Intent(NormalMap), Element(LayerNormalTexture, 0))
        Texture2D   Layer0ArmTexture ("Layer 0 ARM", Category("Layer 0"), Intent(Data), Element(LayerArmTexture, 0))
        Texture2D   Layer0HeightTexture ("Layer 0 Height", Category("Layer 0"), Intent(Data), Element(LayerHeightTexture, 0))
        LandscapeLayerInfo Layer1Layer ("Layer 1 Layer", Category("Layer 1"), Element(Layers, 1))
        Int         Layer1Blend ("Layer 1 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 1")) = 0
        Float       Layer1TileSize ("Layer 1 Tile Size (cm)", Range(10,10000), Category("Layer 1")) = 300
        Color       Layer1Tint ("Layer 1 Tint", Category("Layer 1")) = (1, 1, 1, 1)
        Float       Layer1NormalStrength ("Layer 1 Normal Strength", Range(0,4), Category("Layer 1")) = 1
        Float       Layer1HueVariation ("Layer 1 Hue Variation", Range(0,1), Category("Layer 1")) = 1
        Texture2D   Layer1AlbedoTexture ("Layer 1 Albedo", Category("Layer 1"), Intent(Colour), Element(LayerAlbedoTexture, 1))
        Texture2D   Layer1NormalTexture ("Layer 1 Normal", Category("Layer 1"), Intent(NormalMap), Element(LayerNormalTexture, 1))
        Texture2D   Layer1ArmTexture ("Layer 1 ARM", Category("Layer 1"), Intent(Data), Element(LayerArmTexture, 1))
        Texture2D   Layer1HeightTexture ("Layer 1 Height", Category("Layer 1"), Intent(Data), Element(LayerHeightTexture, 1))
        LandscapeLayerInfo Layer2Layer ("Layer 2 Layer", Category("Layer 2"), Element(Layers, 2))
        Int         Layer2Blend ("Layer 2 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 2")) = 0
        Float       Layer2TileSize ("Layer 2 Tile Size (cm)", Range(10,10000), Category("Layer 2")) = 300
        Color       Layer2Tint ("Layer 2 Tint", Category("Layer 2")) = (1, 1, 1, 1)
        Float       Layer2NormalStrength ("Layer 2 Normal Strength", Range(0,4), Category("Layer 2")) = 1
        Float       Layer2HueVariation ("Layer 2 Hue Variation", Range(0,1), Category("Layer 2")) = 1
        Texture2D   Layer2AlbedoTexture ("Layer 2 Albedo", Category("Layer 2"), Intent(Colour), Element(LayerAlbedoTexture, 2))
        Texture2D   Layer2NormalTexture ("Layer 2 Normal", Category("Layer 2"), Intent(NormalMap), Element(LayerNormalTexture, 2))
        Texture2D   Layer2ArmTexture ("Layer 2 ARM", Category("Layer 2"), Intent(Data), Element(LayerArmTexture, 2))
        Texture2D   Layer2HeightTexture ("Layer 2 Height", Category("Layer 2"), Intent(Data), Element(LayerHeightTexture, 2))
        LandscapeLayerInfo Layer3Layer ("Layer 3 Layer", Category("Layer 3"), Element(Layers, 3))
        Int         Layer3Blend ("Layer 3 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 3")) = 0
        Float       Layer3TileSize ("Layer 3 Tile Size (cm)", Range(10,10000), Category("Layer 3")) = 300
        Color       Layer3Tint ("Layer 3 Tint", Category("Layer 3")) = (1, 1, 1, 1)
        Float       Layer3NormalStrength ("Layer 3 Normal Strength", Range(0,4), Category("Layer 3")) = 1
        Float       Layer3HueVariation ("Layer 3 Hue Variation", Range(0,1), Category("Layer 3")) = 1
        Texture2D   Layer3AlbedoTexture ("Layer 3 Albedo", Category("Layer 3"), Intent(Colour), Element(LayerAlbedoTexture, 3))
        Texture2D   Layer3NormalTexture ("Layer 3 Normal", Category("Layer 3"), Intent(NormalMap), Element(LayerNormalTexture, 3))
        Texture2D   Layer3ArmTexture ("Layer 3 ARM", Category("Layer 3"), Intent(Data), Element(LayerArmTexture, 3))
        Texture2D   Layer3HeightTexture ("Layer 3 Height", Category("Layer 3"), Intent(Data), Element(LayerHeightTexture, 3))
        LandscapeLayerInfo Layer4Layer ("Layer 4 Layer", Category("Layer 4"), Element(Layers, 4))
        Int         Layer4Blend ("Layer 4 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 4")) = 0
        Float       Layer4TileSize ("Layer 4 Tile Size (cm)", Range(10,10000), Category("Layer 4")) = 300
        Color       Layer4Tint ("Layer 4 Tint", Category("Layer 4")) = (1, 1, 1, 1)
        Float       Layer4NormalStrength ("Layer 4 Normal Strength", Range(0,4), Category("Layer 4")) = 1
        Float       Layer4HueVariation ("Layer 4 Hue Variation", Range(0,1), Category("Layer 4")) = 1
        Texture2D   Layer4AlbedoTexture ("Layer 4 Albedo", Category("Layer 4"), Intent(Colour), Element(LayerAlbedoTexture, 4))
        Texture2D   Layer4NormalTexture ("Layer 4 Normal", Category("Layer 4"), Intent(NormalMap), Element(LayerNormalTexture, 4))
        Texture2D   Layer4ArmTexture ("Layer 4 ARM", Category("Layer 4"), Intent(Data), Element(LayerArmTexture, 4))
        Texture2D   Layer4HeightTexture ("Layer 4 Height", Category("Layer 4"), Intent(Data), Element(LayerHeightTexture, 4))
        LandscapeLayerInfo Layer5Layer ("Layer 5 Layer", Category("Layer 5"), Element(Layers, 5))
        Int         Layer5Blend ("Layer 5 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 5")) = 0
        Float       Layer5TileSize ("Layer 5 Tile Size (cm)", Range(10,10000), Category("Layer 5")) = 300
        Color       Layer5Tint ("Layer 5 Tint", Category("Layer 5")) = (1, 1, 1, 1)
        Float       Layer5NormalStrength ("Layer 5 Normal Strength", Range(0,4), Category("Layer 5")) = 1
        Float       Layer5HueVariation ("Layer 5 Hue Variation", Range(0,1), Category("Layer 5")) = 1
        Texture2D   Layer5AlbedoTexture ("Layer 5 Albedo", Category("Layer 5"), Intent(Colour), Element(LayerAlbedoTexture, 5))
        Texture2D   Layer5NormalTexture ("Layer 5 Normal", Category("Layer 5"), Intent(NormalMap), Element(LayerNormalTexture, 5))
        Texture2D   Layer5ArmTexture ("Layer 5 ARM", Category("Layer 5"), Intent(Data), Element(LayerArmTexture, 5))
        Texture2D   Layer5HeightTexture ("Layer 5 Height", Category("Layer 5"), Intent(Data), Element(LayerHeightTexture, 5))
        LandscapeLayerInfo Layer6Layer ("Layer 6 Layer", Category("Layer 6"), Element(Layers, 6))
        Int         Layer6Blend ("Layer 6 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 6")) = 0
        Float       Layer6TileSize ("Layer 6 Tile Size (cm)", Range(10,10000), Category("Layer 6")) = 300
        Color       Layer6Tint ("Layer 6 Tint", Category("Layer 6")) = (1, 1, 1, 1)
        Float       Layer6NormalStrength ("Layer 6 Normal Strength", Range(0,4), Category("Layer 6")) = 1
        Float       Layer6HueVariation ("Layer 6 Hue Variation", Range(0,1), Category("Layer 6")) = 1
        Texture2D   Layer6AlbedoTexture ("Layer 6 Albedo", Category("Layer 6"), Intent(Colour), Element(LayerAlbedoTexture, 6))
        Texture2D   Layer6NormalTexture ("Layer 6 Normal", Category("Layer 6"), Intent(NormalMap), Element(LayerNormalTexture, 6))
        Texture2D   Layer6ArmTexture ("Layer 6 ARM", Category("Layer 6"), Intent(Data), Element(LayerArmTexture, 6))
        Texture2D   Layer6HeightTexture ("Layer 6 Height", Category("Layer 6"), Intent(Data), Element(LayerHeightTexture, 6))
        LandscapeLayerInfo Layer7Layer ("Layer 7 Layer", Category("Layer 7"), Element(Layers, 7))
        Int         Layer7Blend ("Layer 7 Blend (0 Weight, 1 Height, 2 Alpha)", Range(0,2), Category("Layer 7")) = 0
        Float       Layer7TileSize ("Layer 7 Tile Size (cm)", Range(10,10000), Category("Layer 7")) = 300
        Color       Layer7Tint ("Layer 7 Tint", Category("Layer 7")) = (1, 1, 1, 1)
        Float       Layer7NormalStrength ("Layer 7 Normal Strength", Range(0,4), Category("Layer 7")) = 1
        Float       Layer7HueVariation ("Layer 7 Hue Variation", Range(0,1), Category("Layer 7")) = 1
        Texture2D   Layer7AlbedoTexture ("Layer 7 Albedo", Category("Layer 7"), Intent(Colour), Element(LayerAlbedoTexture, 7))
        Texture2D   Layer7NormalTexture ("Layer 7 Normal", Category("Layer 7"), Intent(NormalMap), Element(LayerNormalTexture, 7))
        Texture2D   Layer7ArmTexture ("Layer 7 ARM", Category("Layer 7"), Intent(Data), Element(LayerArmTexture, 7))
        Texture2D   Layer7HeightTexture ("Layer 7 Height", Category("Layer 7"), Intent(Data), Element(LayerHeightTexture, 7))

        // The four arrays the inputs' maps are copied into, slice by slice (TerrainRenderer: an array per map kind,
        // every slice of one kind at one size and format). Engine-built from the Element textures above, never
        // authored; declared by hand in TerrainSurface.glslh as sampler2DArray.
        Texture2DArray LayerAlbedoTexture ("Layer Albedo", EngineSet)
        Texture2DArray LayerNormalTexture ("Layer Normal", EngineSet)
        Texture2DArray LayerArmTexture ("Layer ARM", EngineSet)
        Texture2DArray LayerHeightTexture ("Layer Height", EngineSet)

        // The landscape tile's own maps (LandscapeECSSystem's R16 height / RGBA8 weight copies): material
        // parameters the TerrainRenderer writes per tile, never an artist (EngineSet). Declared by hand in
        // TerrainVertex.glslh / TerrainSurface.glslh; a Binding(1) row skips textures.
        Texture2D   HeightmapTexture ("Heightmap", EngineSet)
        Texture2D   WeightmapTexture ("Weightmap", EngineSet)
    }

    State
    {
        Topology Triangles
        Cull Back
        ZTest Less
        ZWrite On
    }

    // ── The split every stage below repeats ─────────────────────────────────────────────────────────
    //
    // The view is the view block's (Common/CameraUB.glslh, binding 0, TerrainSurface.glslh): the pass keeps no copy
    // of it. Everything per-tile — its frame, sizes, layer modes — is a row of TerrainInstances[]
    // (binding 8), named per draw by the SAME push-constant index that names the material param row.
    //
    // WHY: the terrain pass records every draw of a frame before the GPU executes any of them, and a
    // material's uniform buffer has one copy per frame — so per-terrain fields kept in a uniform block were
    // read as the LAST terrain's values by every terrain (two terrains drew as one). A push constant is
    // snapshotted at record time, so a row named by it cannot be clobbered by the next draw's setup —
    // the exact argument that already moved the material params to Materials[] (MaterialParamRow.hpp).
    // The C++ mirror of TerrainInstance lives in Engine/Graphic/Systems/Scene/Terrain/TerrainBatch.hpp,
    // and the ShaderCacheKey suite asserts both statements of the layout against the compiled SPIR-V.

    // The vertex stage is TerrainVertex.glslh, shared with TerrainGBuffer.shader and TerrainShadow.shader:
    // one statement of the grid, its LOD and its displacement, so the surface the cascades see is the
    // surface the camera sees. The vertex stage projects with the push-constant
    // matrix (m_PushConstants.Transform): the view's JitteredViewProjection here (raster geometry is jittered for TAA), the cascade's matrix in the shadow
    // pass — per draw, snapshotted at record, so one material serves every cascade.
    //
    // THIS PROGRAM IS THE FORWARD RENDER PATH'S. In Deferred the terrain writes the G-buffer instead
    // (TerrainGBuffer.shader) and this pass does not draw, so there is one lighting of the ground per path.

    Vertex
    {
        #include <Programs/Terrain/TerrainVertex.glslh>
    }

    Fragment
    {
        Out(0) vec4 o_Color;
        Out(1) vec4 oVelocity; // the view's velocity, slot 1 of the scene target (TerrainSurface.glslh)
        // The view's thin-geometry coverage, slot 3 of the scene target: this pass writes the view's depth, and the
        // ground is lit as DefaultLit (the G-buffer program packs that model).
        Out(3) float oThinGeometryCoverage;

        #include <Programs/Terrain/TerrainSurface.glslh>
        #include <Common/WeatherSnow.glslh>
        #include <Programs/Terrain/TerrainRain.glslh>

        // THE CLOUD LAYER'S SHADOW ON THE WORLD. The terrain is the surface this feature is FOR — a deck
        // of cumulus drifting over open ground is the whole picture — and it is the surface that never
        // received it: the wrapper lived inside the deferred composite, and a terrain is drawn by neither
        // render path's mesh shaders. At the mesh shaders' slots 20/21: the point and spot lights below take
        // the lit programs' 4/6/7/16, and every material binds these by name (Graphic::CloudShadowBind).
        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform sampler LinearRepeatSampler;
        Uniform(20) texture2D CloudShadowMapTexture;
        #define CloudShadowMapTexture sampler2D(CloudShadowMapTexture, LinearRepeatSampler)
        #include <Generated/Clouds/CloudShadow.glslh>
        Uniform(21) CloudShadowUB
        {
        	DESERT_CloudShadowUniforms_MEMBERS
        };

        // THE receiver, shared verbatim with the deferred composite and the mesh shaders.
        #include <Common/CloudShadowReceiver.glslh>

        // The water's caustics on the sun under a water body (Common/WaterCaustics.glslh; SceneViewInputs::
        // WaterCausticsMap / WaterCausticsFrame, bound by name). Set 1 after ViewIndirect's 0..6.
        layout(set = 1, binding = 7) uniform texture2D WaterCausticsTexture;
        #define WaterCausticsTexture sampler2D(WaterCausticsTexture, LinearRepeatSampler)
        #include <Generated/Water/WaterCaustics.glslh>
        layout(std430, set = 1, binding = 8) readonly buffer WaterCausticsFrameUB
        {
        	DESERT_WaterCausticsFrameHead_MEMBERS
        	WaterCausticsBody WaterCausticsBodies[];
        };
        #define WATER_CAUSTICS_FRAME
        #include <Common/WaterCaustics.glslh>
        // FORWARD ONLY: in the Deferred path the composite applies it to the terrain's G-buffer texels.

        // THE FORWARD GROUND IS SHADED AS A FORWARD MESH IS (Mesh/Surface/Pass_Forward.glslh), through the same
        // headers, so the Forward and the Deferred path light one ground the same way: the sun from the scene's
        // DirectionLightsUB with the cascades' shadow, the sun's contact shadow and the cloud layer; the point and
        // spot lights (the MegaLights volume under Shadows Stochastic, else the pixel's froxel with their shadows);
        // and the view's ambient (the radiance cache where the view traces GI, else the sky's cubes through the sky
        // look; the split-sum LUT; the reflection captures over it) - Mesh/ForwardSceneLighting.glslh.
        // Every block below is written by name by SceneFrameBinding::ApplyTo (TerrainRenderer::PrepareFrame: the
        // Lights, Shadow, Environment and CloudShadow groups this layout declares); every map, the light grid and
        // the captures are the view's scene/view inputs, bound by name by the terrain pass (BindSceneViewInputs).
        // The slot numbers are this layout's own (8/9/10 are the terrain's instance rows and maps, so the
        // environment trio takes the deferred composite's 17/18/19); nothing binds by number.
        //
        // The sun: the one statement of it every lit program reads (Common/DirectionLightsUB.glslh).
        #include <Common/DirectionLightsUB.glslh>
        // The cascaded shadow's two bindings; Mesh/CascadedShadow.glslh reads them by these names.
        layout( binding = 5 ) uniform texture2DArray ShadowCascadesTexture;
        #define ShadowCascadesTexture sampler2DArray(ShadowCascadesTexture, LinearRepeatSampler)
        #include <Mesh/ShadowUB.glslh> // the view's ShadowUB, binding 7 (SceneResources::ShadowUBData)
        #include <Mesh/CascadedShadow.glslh>
        // The contact shadows' march (the Forward path has no opaque scene depth to march: ShadowUB says 0 steps).
        // Read through the shared point-clamped state, as Mesh/Surface/SurfaceTypes.glslh reads them (the local
        // shadow atlas below takes the same state).
        Uniform sampler PointClampSampler;
        #include <Generated/SceneBindings.glslh> // the set-0 slot table (Core::kSceneBindingNames)
        layout( binding = kSceneDepthBinding ) uniform texture2D SceneDepthTexture;
        #define SceneDepthTexture sampler2D(SceneDepthTexture, PointClampSampler)
        layout( binding = kSceneShadingWordBinding ) uniform utexture2D SceneShadingWordTexture;
        #define SceneShadingWordTexture usampler2D(SceneShadingWordTexture, PointClampSampler)
        #include <ShadingModels/ShadingModelContract.glslh>
        #define CONTACT_SHADOW_DEPTH        SceneDepthTexture
        #define CONTACT_SHADOW_VP           cameraUB.JitteredViewProjection
        #define CONTACT_SHADOW_INV_VP       cameraUB.InvJitteredViewProjection
        #define CONTACT_SHADOW_SHADING_WORD SceneShadingWordTexture
        #include <Common/ContactShadow.glslh>
        // The point and spot lights with their shadows (Mesh/ForwardLocalLights.glslh: the light buffers 4/6/16,
        // the grid 29/30, the local shadow atlas and views 38/39). The atlas is read through the shared
        // point-clamped state declared above.
        #include <Mesh/ForwardLocalLights.glslh>

        // The environment: the sky's two cubes, the sky look (Common/SkyLook.glslh) and the split-sum LUT.
        // Separate textures through the shared linear-clamped state, as Mesh/Surface/Pass_Forward.glslh reads them.
        Uniform sampler LinearClampSampler;
        layout( binding = 17 ) uniform textureCube EnvironmentSpecularTexture;
        #define EnvironmentSpecularTexture samplerCube(EnvironmentSpecularTexture, LinearClampSampler)
        layout( binding = 18 ) uniform textureCube EnvironmentIrradianceTexture;
        #define EnvironmentIrradianceTexture samplerCube(EnvironmentIrradianceTexture, LinearClampSampler)
        layout( binding = 19 ) uniform texture2D BrdfLutTexture;
        #define BrdfLutTexture sampler2D(BrdfLutTexture, LinearClampSampler)
        #include <Generated/Environment/SkyLook.glslh>
        layout( binding = 22 ) uniform SkyLookUB
        {
            DESERT_SkyLookGPU_MEMBERS
        }
        skyLook;
        // The view's indirect light as every forward pass reads it (Mesh/Surface/ViewIndirect.glslh): the reflection
        // captures and the view's radiance cache in set 1, as the deferred composite declares them, so the ground's
        // ambient is the view's estimator with the captures around it on both paths.
        #include <Mesh/Surface/ViewIndirect.glslh>
        // The MegaLights translucency volume (Shadows Stochastic): the local lights the forward meshes take from it,
        // shadowed, in place of the froxel loop (31..34, the reserved scene-read range; bound by name).
        #include <Common/MegaLightsVolume.glslh>
        // THE ambient, the same text the forward meshes and the deferred composite compile (DesertSampleAmbient).
        #include <Mesh/AmbientIBL.glslh>
        // THE ONE BRDF: every light and the ambient go through the shading model dispatch the forward meshes and the
        // deferred composite call (ShadingModels/ShadingModelContract.glslh), on the surface the Deferred path's
        // G-buffer stores for the same texel (TerrainGBuffer.shader: DefaultLit, the tinted albedo, metallic 0,
        // the layers' roughness and occlusion).
        #include <Generated/ShadingModels.glslh>
        // After the dispatch, not before: it includes the generated models itself, and a model included ahead of
        // the whole AmbientIBL text above takes its sampler-less half (DefaultLit.shadingmodel), leaving this pass
        // without DesertSampleAmbient (as Mesh/Surface/Pass_Forward.glslh orders them).
        #include <Common/ThinGeometryCoverage.glslh>
        // The roughness this pass shades with is the one TerrainGBuffer stores for the same texel: widened by the
        // ground normal's spread across the pixel (the specular AA).
        #include <Common/SpecularAA.glslh>
        // The local lights and the ambient: the one statement every forward-lit opaque cell shades them with.
        #include <Mesh/ForwardSceneLighting.glslh>

        void main()
        {
            // The ground with its grass layers' cover over it, shaded as TerrainGBuffer packs it (GRASS-DOME):
            // TwoSidedFoliage with the cover's SubsurfaceColor where the cover lies, DefaultLit on bare ground.
            vec3           transmission;
            float          cover;
            float          opacity;
            TerrainSurface s = EvaluateTerrainSurfaceCovered( Material.Tint.rgb, transmission, cover, opacity );
            // The world's rain first (Programs/Terrain/TerrainRain.glslh: the film, puddles in the ground's dips,
            // ripples while it rains), then its snow over it, as a mesh surface takes them (SurfaceWeather.glslh).
            // The ground is a dielectric at UE's default Specular until water stands on it.
            float metallic = 0.0;
            float specular = 0.5;
            DesertApplyLandscapeRain( s, v_WorldPos, normalize( v_Normal ), Material.Porosity, metallic, specular, cover,
                                      transmission );
            // The world's snow (Common/WeatherSnow.glslh) over the ground and the grass's cover alike: where it
            // lies the ground is snow, DefaultLit, and the cover's transmission is buried with it. The layer reads the
            // GEOMETRIC normal (v_Normal), never s.N: the cover bends s.N towards the eye (a grazing canopy's
            // normal, LandscapeApplyGrassCover), which at grazing angles would hold the field - and the far
            // landscape whole - under the snow's up-ness threshold, bare beyond a sharp edge.
            const DesertSnowLayer snow = DesertEvaluateSnow( v_WorldPos, normalize( v_Normal ), 1.0 );
            s.Albedo    = mix( s.Albedo, snow.Albedo, snow.Weight );
            s.Roughness = mix( s.Roughness, snow.Roughness, snow.Weight );
            s.AO        = mix( s.AO, snow.AO, snow.Weight );
            s.N         = normalize( mix( s.N, snow.NormalWS, snow.Weight ) );
            metallic    = mix( metallic, snow.Metallic, snow.Weight );
            specular    = mix( specular, 0.5, snow.Weight ); // the snow is UE's default dielectric, as before the rain
            cover        = snow.Weight > 0.5 ? 0.0 : cover * ( 1.0 - snow.Weight );
            transmission *= 1.0 - snow.Weight;
            vec3 N           = s.N;
            const int  model = cover > 0.0 ? SHADING_MODEL_INDEX_TWO_SIDED_FOLIAGE : SHADING_MODEL_INDEX_DEFAULT_LIT;

            // The eye: the view block's (CameraUB).
            const vec3          eye     = cameraUB.CameraPos;
            const float         roughness = DesertSpecularAA( s.Roughness, N );
            const DesertSurface surface   = DesertMakeSurface( v_WorldPos, N, eye - v_WorldPos, s.Albedo, metallic,
                                                               roughness, specular ); // as TerrainGBuffer packs
            const vec3          sss     = sqrt( clamp( transmission, 0.0, 1.0 ) );
            const DesertPayload payload = cover > 0.0 ? DesertPayload( sss.r, sss.g, sss.b, opacity )
                                                      : DesertPayload( 0.0, 0.0, 0.0, 0.0 );

            // The sun, occluded by the cascades and its contact shadow, then by the cloud layer, then focused by
            // the water's caustics - the order Pass_Forward and the deferred composite assemble it in. The ground
            // always receives sun shadows.
            const vec3  sunDir = normalize( -directionLights.directionLights.Direction.xyz ); // toward the sun
            int         cascade;
            const float shadow = ShadowFactor( kShadowLightSun, v_WorldPos, N, sunDir, cascade ) *
                                 ContactShadowFactor( v_WorldPos, N, sunDir, SunContactShadow, -1.0 ) *
                                 CloudShadowFactor( v_WorldPos ) * WaterCausticsFactor( v_WorldPos );

            vec3 light = vec3( 0.0 );
            for ( uint d = 0u; d < lightsMetadata.DirectionLightCount; d++ )
                light += DesertEvaluateShadingModel(
                     model,
                     DesertSunLight( directionLights.directionLights.Direction.xyz,
                                     directionLights.directionLights.ColorIntensity.rgb *
                                          directionLights.directionLights.ColorIntensity.a,
                                     shadow, shadow, directionLights.directionLights.Direction.w ), // the cover's transmitted light is shadowed as its surface (no caster depth here)
                     surface, payload );

            // The point and spot lights (the MegaLights volume under Shadows Stochastic, else the pixel's froxel) and
            // the view's ambient under the layers' occlusion (the ARM maps' AO, the G-buffer's material AO on the
            // Deferred path), as a forward mesh takes them (Mesh/ForwardSceneLighting.glslh). The ground is no
            // subsurface receiver.
            const DesertForwardLocalLighting local = DesertForwardLocalLights(
                 model, gl_FragCoord.xy, v_WorldPos, N, -1.0, surface, payload );
            light += local.Light;
            const vec3 ambient = DesertForwardAmbient( model, surface, local.Indirect, s.AO,
                                                       gl_FragCoord.xy, payload );

            // Stored pre-exposed (ViewFrame::PreExposure), like the deferred composite and the forward mesh pass.
            o_Color   = vec4( ( light + ambient ) * cameraUB.PreExposure, 1.0 );
            oVelocity = TerrainVelocity();
            oThinGeometryCoverage = DesertThinGeometryCoverage( SHADING_MODEL_INDEX_DEFAULT_LIT );
        }
    }
}
