#pragma once

#include <Common/Core/AssetHandle.hpp>

#include <cstddef>
#include <memory>

namespace Desert::Assets
{
    using AssetHandle = Common::AssetHandle;

    template <typename T>
    using Asset = std::shared_ptr<T>;

    using NullAsset = std::nullptr_t;

    enum class AssetTypeID
    {
        Unknown = 0,
        Mesh,
        Material,
        Texture2D,
        Skybox,
        Shader,
        Skeleton,
        Animation,
        Prefab,
        // The volumetric clouds' 3D noise (`.dcnv`). A first-class asset rather than a bake output, so an
        // artist can author several and drop one into the cloud component's slot — see
        // Engine/Assets/CloudNoiseVolume.hpp.
        CloudNoiseVolume,
        // A named kind of cloud (`.decloudtype`): the twelve numbers a vertical profile is generated from,
        // plus the noise volume its edge is cut from. A first-class asset because the owner's request was
        // exactly that an artist be able to make one and load it into a slot — see
        // Engine/Assets/CloudTypeData.hpp.
        CloudType,
        // A sculpted cloud BODY (`.dcmv`): 128 x 64 x 128 voxels of dimensional profile, detail type,
        // density scale and cutout envelope, placed in the sky by an entity's transform. The seam's
        // authored producer — the half of the cloud field that can be a shape the procedural one cannot
        // make — see Engine/Assets/CloudModellingVolume.hpp.
        CloudModellingVolume,
        // A PAINTED cloud layout (`.dclayout`): a four-channel pattern saying where each of the layer's
        // species slots lives, and a signed mask that adds or removes cloud regionally. Unreal's
        // `Layout_CloudGlobalPattern` and `Layout_GlobalCloudMask` as data rather than as a material graph
        // — decision D-5 stands, and these are tables, not nodes. Read at the BAKE and never in the march,
        // so a painting costs the hottest pass of the frame nothing — see Engine/Assets/CloudLayout.hpp.
        CloudLayout,
        // A UI THEME (`.detheme`): named colours, metrics and fonts, plus the styles that bind them to
        // the UI element set's slots. A first-class asset because a theme that is not a file cannot be
        // made, named, duplicated or dropped into a canvas's slot, and a game that ships two looks would
        // otherwise need the engine rebuilt to get the second one — see Engine/Assets/UIThemeData.hpp.
        UITheme,
        // A table of translated strings (`.destrings`): key -> text, per language, per grammatical form.
        // A first-class asset because it is authored content with a file of its own, and because loading
        // one PUBLISHES it to the process's lookup — which is what makes a translation edit reach the
        // screen without a restart. See Engine/Localization/StringTable.hpp.
        StringTable,

        // A CONTROL RIG (`.derig`): the controls an animator grabs, their parent spaces, and which bone
        // each one drives. A first-class asset because tier T5 shipped four working halves of a rig — a
        // hierarchy, a manipulator, keying and a pipeline stage — and NO way for a scene to have one: a
        // `ControlRigStage` had to be built in C++ by a caller that did not exist. See
        // Engine/Assets/Serialization/ControlRig.hpp.
        ControlRig,

        // A SHADER GRAPH (`.dgraph`): the node document an artist authors a material in, which COMPILES
        // to a Desert Shader Language file. A first-class asset not because anything at runtime reads a
        // graph — nothing does, the runtime reads the compiled `.shader` — but because a handle is what
        // makes the editor's last tool-that-edits-something a document: one window per graph, opened by
        // subject, with no path left where a second graph replaces the first one's unsaved work. That was
        // refusal U7-2, and this enumerator is what spends it. See Engine/Assets/ShaderGraphAsset.hpp.
        ShaderGraph,

        // AN ANIMATION STATE MACHINE (`.danimgraph`): states, transitions, conditions and the parameters
        // they compare. A first-class asset because the graph used to be a JSON STRING INSIDE THE ENTITY,
        // so two characters could not share one walk graph and copying it meant copying a blob — the
        // mirror of the shader graph's defect one line above, and cured by the same thing. See
        // Engine/Assets/AnimGraphAsset.hpp.
        AnimGraph,

        // A RETARGET (`.retarget`): the rig PAIR a foreign clip is played through — the source rig by
        // signature, the two pelvis bones, both retarget poses, the chains and the renames. A first-class
        // asset because tier T6.2 shipped a measured three-stage retargeting pipeline (limb length
        // 0.000024 % against `JPH::SkeletonMapper`'s 7.934 %) and NO way for a scene to have one: a
        // `RetargetSetup` had to be filled in in C++ by a caller that did not exist. See
        // Engine/Assets/Serialization/Retarget.hpp.
        Retarget,

        // A FOLIAGE TYPE (`.defoliage`): UE's UFoliageType_InstancedStaticMesh — the mesh a foliage field
        // draws and the numbers the paint brush scatters it with. A first-class asset so one grass is ONE
        // file every field painted with it shares — see Engine/Assets/FoliageTypeAsset.hpp.
        FoliageType,
        // A LANDSCAPE LAYER INFO (`.delayerinfo`): UE's ULandscapeLayerInfoObject — the name a landscape's
        // weight plane is keyed by and the numbers a paint stroke normalises with. A first-class asset so one
        // "Grass" is ONE file every landscape painting it shares — see
        // Engine/Assets/LandscapeLayerInfoAsset.hpp.
        LandscapeLayerInfo,
        // A LEVEL SEQUENCE (`.dseq`): UE's ULevelSequence — a Timeline::Sequence (host LevelSequence) whose
        // Entity bindings name entities of the scene that places it through a LevelSequenceComponent. See
        // Engine/Assets/LevelSequenceAsset.hpp.
        LevelSequence,
        // A VFX SYSTEM (`.dfx`): UE's UNiagaraSystem with its emitters embedded — emitters, their module
        // stacks as data, User.* parameters, category and tags. See Engine/Assets/Serialization/VFXSystem.hpp.
        VFXSystem,
        // A FRACTURE (`.dfrac`): UE's UGeometryCollection — a static mesh baked into Voronoi pieces, their
        // cluster hierarchy, damage thresholds and convex hulls (Engine/Destruction/FractureBake.hpp). See
        // Engine/Assets/FractureAsset.hpp.
        Fracture,
        // A WATER WAVE SET (`.dwaves`): UE's UWaterWavesAsset — a seeded Gerstner generator whose waves every
        // water body naming it shares. See Engine/Assets/WaterWavesAsset.hpp.
        WaterWaves,
        // A WATER LIQUID (`.deliquid`): density, drag and look of the liquid a water body holds.
        WaterLiquid,
        // AN INPUT ACTION (`.deinputaction`): UE's UInputAction — what the player can do (Jump, Move), its value
        // type and whether it consumes the keys mapped to it. See Engine/Assets/EnhancedInputAssets.hpp.
        InputAction,
        // AN INPUT MAPPING CONTEXT (`.deinputcontext`): UE's UInputMappingContext — keys mapped to actions with
        // their modifier and trigger stacks. See Engine/Assets/EnhancedInputAssets.hpp.
        InputMappingContext,
        // A PHYSICS ASSET (`.dephysasset`): UE's UPhysicsAsset — one sphere / box / capsule body per bone and the
        // swing-twist joints between them, naming its skeleton by GUID (Engine/Physics/PhysicsAssetFormat.hpp).
        // See Engine/Assets/PhysicsAsset.hpp.
        PhysicsAsset,
        // A SOUND (`.desound`): UE's USoundWave — a text asset naming its imported source file (.wav/.ogg/
        // .mp3/.flac beside it) under a GUID. Every reference to a sound (a sequence's Audio section, an
        // AudioSourceComponent) names this GUID; the source path lives only here — see
        // Engine/Assets/SoundAsset.hpp.
        Sound,
        // A VFX DATA CHANNEL (`.dfxch`): UE's UNiagaraDataChannel - the payload layout gameplay writes entries of
        // and Spawn from Channel emitters read. See Engine/Assets/VFXDataChannelAsset.hpp.
        VFXDataChannel,
        // A LANDSCAPE GRASS TYPE (`.degrasstype`): UE's ULandscapeGrassType — the varieties (mesh, density,
        // scale, cull distances) a layer info grows. The instances are never stored: the GPU generates them
        // around the camera every frame — see Landscape/Public/LandscapeGrassTypeAsset.hpp and
        // Graphic/Systems/Scene/Grass/GrassRenderer.hpp.
        LandscapeGrassType,
        // A WORLD PARAMETER COLLECTION (`.dworldparams`): UE's UMaterialParameterCollection — named world values
        // every material can read and gameplay can set. See Engine/Assets/WorldParametersAsset.hpp.
        WorldParameters,
        // A WEATHER PRESET (`.dweatherpreset`): one weather as data, named by weather zones and SetWeather.
        // See Engine/Assets/WeatherPresetAsset.hpp.
        WeatherPreset,
        // A VFX EFFECT TYPE (`.dfxtype`): UE's UNiagaraEffectType - the per-Effects-level scalability
        // (MaxDistance, SpawnCountScale) a family of VFX systems shares; a `.dfx` names it by stem. See
        // Engine/Assets/VFXEffectTypeAsset.hpp.
        VFXEffectType,
        // A SUBSURFACE PROFILE (`.dsssprofile`): UE USubsurfaceProfile - the Burley parameters a material of the
        // SubsurfaceProfile shading model names. See Engine/Assets/SubsurfaceProfileAsset.hpp.
        SubsurfaceProfile,
        // A VFX MODULE (`.dfxmod`): UE's UNiagaraScript of Usage Module - one stack module (its inputs, the
        // attributes it touches, its GLSL, the stages it may run in) that a system's stack names by GUID. See
        // Engine/Assets/VFXModuleAsset.hpp.
        VFXModule,
        // AN IES LIGHT PROFILE (`.dies`): UE UTextureLightProfile - the photometric data a point, spot or rect
        // light is shaped by, imported from a `.ies`. See Engine/Assets/IesProfileAsset.hpp.
        IesProfile,
        // A BAKED SPARSE VOLUME (`.dsvol`): UE USparseVolumeTexture - a simulated smoke / fire grid stored as the
        // bricks that hold medium plus a page table, sampled by a HeterogeneousVolumeComponent. See
        // Engine/Assets/SparseVolumeAsset.hpp.
        SparseVolume,
        // A GAME'S TYPED DATA ASSET (`.dasset`): UE's UPrimaryDataAsset - ONE kind whose payload is any reflected
        // struct a game module registers by name (DataAssetTypeRegistry), so a weapon, an ability or a loot table
        // is an asset without a new enumerator here or a case in any switch (COUPLING-AUDIT #6). This is the LAST
        // engine enumerator a game's data needs. See Engine/Assets/DataAsset.hpp.
        DataAsset,

        // NOT an asset type: the number of them. Every new type is added ABOVE this line, and adding one
        // turns the AssetHandleStability census red until the type is entered in that suite's catalogue.
        // That red is the only reason this enumerator exists: an asset type whose handle stability nobody
        // asserts is exactly how five types kept a random per-launch identity for as long as they did.
        Count,
    };

    /**
     * @brief Is this type's lifetime the PROJECT's rather than the scene's?
     *
     * MEASURED, not assumed. The eviction sweep traces reachability from the components of every live
     * scene (Engine/Core/SceneAssetRoots.hpp), so an asset no component NAMES is unreachable by
     * construction and is released. A string table is named by no component and can never be: a `#key` in
     * an authored label is a STRING, not an `AssetHandle`, which is the whole point of the sigil. So the
     * first sweep after a scene loaded swept both shipped tables out — measured on UI_ElementProbe, where
     * the log read "String table ... loaded: 22 keys" at boot and "key 'probe.title' is in none of the 0
     * loaded string tables" three seconds later, with every keyed label on screen replaced by its own key.
     *
     * The fix is not a root: there is nothing to hang one on. It is the statement that some content does
     * not belong to a world at all. A `switch` with NO `default:` so that -Wswitch reports a new asset
     * type here, at the point where somebody has to decide which side of the line it is on.
     */
    constexpr bool IsProjectScopedAsset( const AssetTypeID type )
    {
        switch ( type )
        {
            case AssetTypeID::StringTable:
            // AN EFFECT TYPE IS PROJECT-SCOPED for the string table's reason: a `.dfx` names it by its file STEM
            // (VFXSystemData::EffectType), not by `AssetHandle`, so the reachability walk cannot see it - and a
            // swept-out type would leave every VFXWorld reading a copy hot reload no longer reaches.
            case AssetTypeID::VFXEffectType:
                return true;
            case AssetTypeID::Unknown:
            case AssetTypeID::Mesh:
            case AssetTypeID::Material:
            case AssetTypeID::Texture2D:
            case AssetTypeID::Skybox:
            case AssetTypeID::Shader:
            case AssetTypeID::Skeleton:
            case AssetTypeID::Animation:
            case AssetTypeID::Prefab:
            case AssetTypeID::CloudNoiseVolume:
            case AssetTypeID::CloudType:
            case AssetTypeID::CloudModellingVolume:
            case AssetTypeID::CloudLayout:
            // A THEME IS SCENE-SCOPED, and that is a decision rather than the fallthrough it used to be.
            // It looks like a sibling of StringTable — both are project-wide authoring concepts — but the
            // property this switch asks about is not "how does an author think of it", it is "can the
            // reachability walk SEE it". A string table cannot be seen: a `#key` in a label is a string,
            // which is the whole point of the sigil. A theme can: `UICanvasData::Theme` is an
            // `AssetHandle`, and SceneAssetRoots.cpp:101 marks it with "a UI canvas is themed by it". So
            // the ordinary rule already holds it alive for exactly as long as a live canvas names it, and
            // exempting it from eviction would keep every theme ever opened resident for nothing.
            case AssetTypeID::UITheme:
            // A RIG IS SCENE-SCOPED for the theme's reason and by the same mechanism:
            // `ControlRigData::Rig` is an `AssetHandle`, so the reachability walk can see it and the
            // ordinary rule holds it alive for exactly as long as a live entity names it.
            case AssetTypeID::ControlRig:
            // A SHADER GRAPH IS SCENE-SCOPED, and the decision is the interesting half. It looks
            // project-wide — no component holds an `AssetHandle` to one, so the reachability walk cannot
            // see it, which is the exact shape that made StringTable project-scoped. The difference is
            // what an unreachable graph COSTS: a string table that is swept out takes every localized
            // label on screen with it, while a graph that is swept out costs nothing at all, because
            // nothing but an open editor window ever reads one and that window holds its own copy. So the
            // ordinary rule is right here for the ordinary reason — an asset nothing names is released —
            // and exempting graphs would keep every graph ever opened resident to protect a reader that
            // does not exist.
            case AssetTypeID::ShaderGraph:
            // AN ANIM GRAPH IS SCENE-SCOPED, and unlike the shader graph above it is so for the ORDINARY
            // reason rather than by argument: `AnimationComponent::GraphAsset` is an `AssetHandle`, so
            // the reachability walk can see it (SceneAssetRoots.cpp marks it with "an entity is animated
            // by it") and the ordinary rule holds it alive for exactly as long as a live entity names it.
            case AssetTypeID::AnimGraph:
            // A RETARGET IS SCENE-SCOPED for the anim graph's reason and by the same mechanism:
            // `RetargetData::Retarget` is an `AssetHandle`, so the reachability walk can see it
            // (SceneAssetRoots marks it with "an entity plays a foreign clip through it") and the ordinary
            // rule holds it alive for exactly as long as a live entity names it. Its own source-rig
            // dependency is held the way `.skmesh` holds one, so the rig follows the retarget rather than
            // needing a root of its own.
            case AssetTypeID::Retarget:
            // A FOLIAGE TYPE IS SCENE-SCOPED for the retarget's reason: `FoliageComponent::FoliageType` is
            // an `AssetHandle` the reachability walk sees (SceneAssetRoots).
            case AssetTypeID::FoliageType:
            // A LAYER INFO IS SCENE-SCOPED for the retarget's reason: `LandscapeComponent::Layers` holds
            // `AssetHandle`s the reachability walk sees (SceneAssetRoots).
            case AssetTypeID::LandscapeLayerInfo:
            // A GRASS TYPE IS SCENE-SCOPED for the layer info's reason: it is reached through the layer info
            // that names it, and a layer info is itself scene-scoped.
            case AssetTypeID::LandscapeGrassType:
            // A LEVEL SEQUENCE IS SCENE-SCOPED for the retarget's reason: `LevelSequenceComponent::Sequence`
            // is an `AssetHandle` held by a live entity.
            case AssetTypeID::LevelSequence:
            // A VFX SYSTEM IS SCENE-SCOPED for the retarget's reason: the placing VFXComponent (VFX-03) holds
            // its `AssetHandle`, and a system no live entity names has nothing to show.
            case AssetTypeID::VFXSystem:
            // A FRACTURE IS SCENE-SCOPED for the retarget's reason: the entity that breaks names it through
            // an `AssetHandle` (UE's UGeometryCollectionComponent::RestCollection), so it lives exactly as
            // long as a live entity holds it.
            case AssetTypeID::Fracture:
            // A WAVE SET IS SCENE-SCOPED for the retarget's reason: the water body that names it holds its
            // `AssetHandle`, and a wave set no live entity names displaces nothing.
            case AssetTypeID::WaterWaves:
            case AssetTypeID::WaterLiquid:
            // A MAPPING CONTEXT IS SCENE-SCOPED for the retarget's reason: the player's
            // EnhancedInputPlayerComponent names it by `AssetHandle` (UE: the contexts a pawn adds at BeginPlay).
            case AssetTypeID::InputMappingContext:
            // AN INPUT ACTION IS SCENE-SCOPED with the context that maps it: the subsystem copies the action's
            // data when the context is added, so an action no live context names has nothing left to drive.
            case AssetTypeID::InputAction:
            // A PHYSICS ASSET IS SCENE-SCOPED for the retarget's reason: the ragdolled entity names it through an
            // `AssetHandle` (UE's USkeletalMeshComponent::PhysicsAssetOverride), so it lives as long as that
            // entity.
            case AssetTypeID::PhysicsAsset:
            // A SOUND IS SCENE-SCOPED for the retarget's reason: `AudioSourceData::Sound` is an `AssetHandle`
            // held by a live entity.
            case AssetTypeID::Sound:
            // A VFX DATA CHANNEL IS SCENE-SCOPED for the retarget's reason: the scene's VFXWorld registers it by
            // handle (VFXDataChannels::Register) and a channel no scene uses has no entries to carry.
            case AssetTypeID::VFXDataChannel:
            // A WORLD PARAMETER COLLECTION IS SCENE-SCOPED for the retarget's reason: the scene's settings name it
            // by `AssetHandle` (SceneSettings::WorldParameters), and a collection no scene names has no world.
            case AssetTypeID::WorldParameters:
            // A WEATHER PRESET IS SCENE-SCOPED likewise: weather zones name it by `AssetHandle`.
            case AssetTypeID::WeatherPreset:
            // A SUBSURFACE PROFILE is held by the renderer's registry for as long as a material names it.
            case AssetTypeID::SubsurfaceProfile:
            // A VFX MODULE IS SCENE-SCOPED for the shader graph's reason: no component holds its handle, the stack
            // compiler reads the file through the registry row of its GUID (VFX::RegistryModuleResolver), and a
            // module asset object exists only while an editor document holds one.
            case AssetTypeID::VFXModule:
            // AN IES PROFILE IS SCENE-SCOPED: a light names it by handle, and Runtime::IesProfileService reads the
            // file into its atlas on the first ask; no asset object is held.
            case AssetTypeID::IesProfile:
            // A SPARSE VOLUME IS SCENE-SCOPED for the profile's reason: a heterogeneous volume names it by handle and
            // the renderer's brick residency reads the file on the first sight; no asset object is held.
            case AssetTypeID::SparseVolume:
            // A DATA ASSET IS SCENE-SCOPED for the retarget's reason: a component's `AssetHandle` field names it
            // (a weapon component's WeaponDef), so the reachability walk sees it while a live entity holds it.
            case AssetTypeID::DataAsset:
            case AssetTypeID::Count:
                return false;
        }
        // Unreachable for every enumerator above.
        return false;
    }

    // The enumerator's name, for the one caller that has to say WHICH types disagreed: AssetManager's
    // typed lookup, when a record turns out to hold something other than what was asked for. "type 4 was
    // requested as type 10" is a number the reader then has to go and decode; "Skybox was requested as
    // CloudType" is the defect itself, spelled out.
    //
    // Deliberately a switch with NO `default:` label: -Wswitch then reports a new enumerator here, at the
    // point of the omission. A `default:` would swallow it and put the wrong name in the one message whose
    // whole job is to be trusted — and a name table that quietly falls behind its enum is exactly the
    // two-places-must-agree defect this subsystem keeps paying for. The trailing return is NOT that
    // default: it is reached only by a value no enumerator names (an enum's underlying type admits those),
    // and every named one is handled above. AssetHandleStability asserts that claim over the whole enum.
    constexpr const char* AssetTypeName( const AssetTypeID type )
    {
        switch ( type )
        {
            case AssetTypeID::Unknown:
                return "Unknown";
            case AssetTypeID::Mesh:
                return "Mesh";
            case AssetTypeID::Material:
                return "Material";
            case AssetTypeID::Texture2D:
                return "Texture2D";
            case AssetTypeID::Skybox:
                return "Skybox";
            case AssetTypeID::Shader:
                return "Shader";
            case AssetTypeID::Skeleton:
                return "Skeleton";
            case AssetTypeID::Animation:
                return "Animation";
            case AssetTypeID::Prefab:
                return "Prefab";
            case AssetTypeID::CloudNoiseVolume:
                return "CloudNoiseVolume";
            case AssetTypeID::CloudType:
                return "CloudType";
            case AssetTypeID::CloudModellingVolume:
                return "CloudModellingVolume";
            case AssetTypeID::CloudLayout:
                return "CloudLayout";
            case AssetTypeID::UITheme:
                return "UITheme";
            case AssetTypeID::StringTable:
                return "StringTable";
            case AssetTypeID::ControlRig:
                return "ControlRig";
            case AssetTypeID::ShaderGraph:
                return "ShaderGraph";
            case AssetTypeID::AnimGraph:
                return "AnimGraph";
            case AssetTypeID::Retarget:
                return "Retarget";
            case AssetTypeID::FoliageType:
                return "FoliageType";
            case AssetTypeID::LandscapeLayerInfo:
                return "LandscapeLayerInfo";
            case AssetTypeID::LandscapeGrassType:
                return "LandscapeGrassType";
            case AssetTypeID::LevelSequence:
                return "LevelSequence";
            case AssetTypeID::VFXSystem:
                return "VFXSystem";
            case AssetTypeID::Fracture:
                return "Fracture";
            case AssetTypeID::WaterWaves:
                return "WaterWaves";
            case AssetTypeID::WaterLiquid:
                return "WaterLiquid";
            case AssetTypeID::InputAction:
                return "InputAction";
            case AssetTypeID::InputMappingContext:
                return "InputMappingContext";
            case AssetTypeID::PhysicsAsset:
                return "PhysicsAsset";
            case AssetTypeID::Sound:
                return "Sound";
            case AssetTypeID::VFXDataChannel:
                return "VFXDataChannel";
            case AssetTypeID::WorldParameters:
                return "WorldParameters";
            case AssetTypeID::WeatherPreset:
                return "WeatherPreset";
            case AssetTypeID::VFXEffectType:
                return "VFXEffectType";
            case AssetTypeID::SubsurfaceProfile:
                return "SubsurfaceProfile";
            case AssetTypeID::VFXModule:
                return "VFXModule";
            case AssetTypeID::IesProfile:
                return "IesProfile";
            case AssetTypeID::SparseVolume:
                return "SparseVolume";
            case AssetTypeID::DataAsset:
                return "DataAsset";
            case AssetTypeID::Count:
                return "Count";
        }
        return "Unknown";
    }
} // namespace Desert::Assets