#pragma once

#include <Common/Content/ContentKinds.hpp>
#include <Common/Core/Constants.hpp>

#include <array>
#include <filesystem>
#include <string_view>
#include <vector>

namespace Common::Content
{
    // WHERE each content kind lives and what extension names it: the scan-side half of the census whose
    // identity half (the enum and its names) is ContentKinds.hpp. Split so the 700 translation units that
    // only name a kind do not compile <filesystem> and Constants.hpp.
    //
    // THE CENSUS OF WHAT THIS ENGINE CALLS CONTENT: every kind of file a scan can bring into the
    // project, where it lives, and what extension names it.
    //
    // ── WHY IT EXISTS, AND WHAT IT REPLACED ───────────────────────────────────────────────────────
    //
    // These seventeen (root, extension) pairs were sixteen `ProcessAssetFiles<T>( ROOT, EXTENSIONS, ... )`
    // call sites in the boot scanner (the deleted `AssetPreloader.cpp`) and nowhere else. That was survivable
    // while the boot walked the directories itself — the call site WAS the list. It stopped being survivable with
    // the cooked registry (GAP_ANALYSIS T2.4): the cook now enumerates content and the boot reads a file, so the
    // producer and the consumer are in different programs, and a kind known to one and not the other
    // is content that exists in the editor and is absent from the shipped game. That is precisely the
    // shape `PackagedContentTrees.hpp` was written for after the packager forgot fonts and icons and
    // no `.ttf` reached a built game.
    //
    // ── WHAT THE ROW IS, AND WHAT IT IS NOT ───────────────────────────────────────────────────────
    //
    // A row says WHERE a kind is enumerated from and WHAT names it. It says nothing about the C++ class
    // that loads it, the priority it loads at, or whether it loads eagerly — all three are properties
    // of the call site and two of them differ between kinds that share everything else here. Putting
    // them in this table would mean a template parameter in a constexpr row, which is not expressible,
    // and would turn a census anyone can read into a dispatch mechanism.
    //
    // ── WHY IT IS IN `Common` AND NOT BESIDE THE LOADER ───────────────────────────────────────────
    //
    // Four programs have to agree on this list and only one of them links the engine: the editor's cook
    // writes the rows, both hosts read them, the standalone `AssetRegistryTool` bootstraps a project
    // that has never been cooked (Tools link `Common` only — see Tools/PakTool/CMakeLists.txt), and the
    // cook gate in CI holds the list against the content tree. A census one of them could not include
    // would be a census with a copy, which is the shape this file exists to end.
    //
    // It carries NO asset class and no priority. Those are properties of the call site — a template
    // argument is not data — and keeping them out is what lets the census live below the engine.
    //
    // ── THE ROOT IS A POINTER TO THE LIVE CONSTANT ────────────────────────────────────────────────
    //
    // Taking the address of one of `Constants::Path`'s named views is supported and survives
    // `SetProjectRoot` (Constants.hpp says so beside them, and `AssetHandle`'s own root table and the
    // packager's tree census both do it). A row therefore follows a project switch for free, where a
    // copied path would have frozen the sandbox's layout into this header.
    struct ContentKindSpec
    {
        // The name written into the registry's `kind` column and read back out of it. One word, and
        // it is the ONE spelling: `Common::Utils::AssetRegistry` holds it as an opaque string because
        // `Common` must not learn the engine's content taxonomy, so this array is where the taxonomy
        // and its spelling meet.
        std::string_view Name;
        // Lower case, with the dot, as `std::filesystem::path::extension()` produces it.
        std::string_view Extension;
        // The live constant the kind is enumerated from.
        const std::filesystem::path* Root;
        // The top-level member of the kind's own JSON document that states its display name, or empty for a
        // kind whose name is its file's stem. Read by the registry scan into the row's Name tag, so a list
        // shows the name without loading the asset; the loader reads the same member through its own struct,
        // and the PickerRegistryRows suite holds the two equal over the corpus.
        std::string_view DisplayNameMember = {};
        // A second root, the project's own, for a kind whose Root is engine-only (outside ASSETS_PATH).
        // UE's AddShaderSourceDirectoryMapping("/Project", ...): the engine's programs AND the project's are
        // the one kind in the one registry, the project's keyed under its assets mount (assets:Shaders/...).
        // Null for every kind rooted inside the assets tree - those already get the engine twin.
        const std::filesystem::path* ProjectRoot = nullptr;

        // A kind with no root and no extension is one a file can only STATE in its header, never be
        // found as by the directory walk: a redirector (AF10b) sits at the old path under the moved
        // asset's own name and extension, so neither column could describe where it is.
        [[nodiscard]] bool StatedOnly() const
        {
            return Root == nullptr;
        }
    };

    // Index-matched to ContentKind. Adding an enumerator without a row here does not compile, which is
    // the entire reason the enum carries COUNT.
    inline std::array<ContentKindSpec, CONTENT_KIND_COUNT> ContentKinds()
    {
        namespace P = Constants::Path;
        namespace E = Constants::Extensions;
        return { {
             /* StaticMesh           */ { KindName( ContentKind::StaticMesh ), E::STATIC_MESH, &P::ASSETS_PATH },
             // Skinned meshes, rigs and clips are authored content (the importer writes them beside their
             // source, the Sequencer into the assets tree), rooted where every other kind is (AF8b).
             /* SkinnedMesh          */ { KindName( ContentKind::SkinnedMesh ), E::SKINNED_MESH, &P::ASSETS_PATH },
             /* Skeleton             */ { KindName( ContentKind::Skeleton ), ".skeleton", &P::ASSETS_PATH },
             /* Animation            */ { KindName( ContentKind::Animation ), ".anim", &P::ASSETS_PATH, "Name" },
             // Texture assets (.detex, AF3) sit anywhere under the assets root -- loose, beside a mesh, in a
             // pack -- and the Skybox root nests inside it: the two kinds share an extension and are told
             // apart by the longest root that contains the file (ContentScan's KindOfContentFile).
             // NOT A TEXTURE: the painted cloud masks (Clouds/Layouts/*.png) stay plain PNGs, because a
             // .dclayout reads their texels on the CPU at bake time (CloudLayoutAsset) -- they are the
             // layout's source data, never sampled on the GPU, so there is no platform data to derive.
             /* Texture              */ { KindName( ContentKind::Texture ), ".detex", &P::ASSETS_PATH },
             // Materials are editable CONTENT anywhere under the assets root (UE: a material is a package
             // like any other): imported per-mesh subfolders and editor-created files land in Materials/,
             // but a world's baked HLOD materials sit beside its HLODs (<world>_HLOD/M_<cell>.demat). Rooting
             // the kind at Materials/ kept those out of the gather, so the cook shipped them with no registry
             // row and a packaged game could not resolve them. `.demat` is the kind's own extension, so the
             // wider root claims no other kind's file.
             /* Material             */ { KindName( ContentKind::Material ), E::MATERIAL_EXTENSION, &P::ASSETS_PATH },
             /* Skybox               */ { KindName( ContentKind::Skybox ), ".detex", &P::SKYBOX_PATH },
             // The engine's programs and the project's own (Content/Shaders/, UE's /Project mapping): one kind,
             // one registry, two roots (ScanRootsOf).
             /* Shader               */ { KindName( ContentKind::Shader ), ".shader", &P::SHADERDIR_PATH, {}, &P::PROJECT_SHADER_PATH },
             // The four cloud kinds. CloudNoiseVolume's root is `Clouds/` itself, which CONTAINS the
             // other three roots — that is not a mistake to tidy up: the extension is what separates
             // them, and narrowing this root would change which files the engine finds.
             /* CloudNoiseVolume     */ { KindName( ContentKind::CloudNoiseVolume ), ".dcnv", &P::CLOUD_NOISE_PATH },
             /* CloudType            */ { KindName( ContentKind::CloudType ), ".decloudtype", &P::CLOUD_TYPE_PATH, "DisplayName" },
             /* CloudModellingVolume */ { KindName( ContentKind::CloudModellingVolume ), ".dcmv", &P::CLOUD_VOLUME_PATH },
             /* CloudLayout          */ { KindName( ContentKind::CloudLayout ), ".dclayout", &P::CLOUD_LAYOUT_PATH },
             /* UITheme              */ { KindName( ContentKind::UITheme ), ".detheme", &P::UI_THEME_PATH, "DisplayName" },
             /* ControlRig           */ { KindName( ContentKind::ControlRig ), ".derig", &P::CONTROL_RIG_PATH, "Name" },
             /* AnimGraph            */ { KindName( ContentKind::AnimGraph ), ".danimgraph", &P::ANIM_GRAPH_PATH, "Name" },
             /* Retarget             */ { KindName( ContentKind::Retarget ), ".retarget", &P::RETARGET_PATH, "Name" },
             /* FoliageType          */ { KindName( ContentKind::FoliageType ), ".defoliage", &P::FOLIAGE_TYPE_PATH },
             /* LandscapeLayerInfo   */ { KindName( ContentKind::LandscapeLayerInfo ), ".delayerinfo", &P::LANDSCAPE_LAYER_INFO_PATH },
             /* StringTable          */ { KindName( ContentKind::StringTable ), ".destrings", &P::LOCALIZATION_PATH },
             // A partitioned world's cooked cells and its index (WP8, in the AF1 envelope since AF2) sit beside
             // their scene, in `Worlds/X.dwworld/` (WorldCells::CookedWorldDirectory). Derived by the cook and
             // never committed; the extensions are WorldCells' kCellExtension and kIndexFileName's, which the
             // WorldCells suite holds equal to these.
             /* WorldCell            */ { KindName( ContentKind::WorldCell ), ".dwcell", &P::SCENE_PATH },
             /* WorldIndex           */ { KindName( ContentKind::WorldIndex ), ".dwindex", &P::SCENE_PATH },
             // Scenes and prefabs are assets with an identity (AF6f): their text header names this kind.
             /* Scene                */ { KindName( ContentKind::Scene ), E::SCENE_EXTENSION, &P::SCENE_PATH },
             /* Prefab               */ { KindName( ContentKind::Prefab ), E::PREFAB_EXTENSION, &P::PREFAB_PATH },
             // UE's UObjectRedirector: the header-only file a move leaves at the old path, naming the moved
             // asset's GUID (Common/Content/AssetRedirector.hpp). Stated only: see ContentKindSpec::StatedOnly.
             /* Redirector           */ { KindName( ContentKind::Redirector ), "", nullptr },
             // UE's ULevelSequence: a TMLN block whose header states this kind (LevelSequenceAsset.hpp).
             /* LevelSequence        */ { KindName( ContentKind::LevelSequence ), ".dseq", &P::LEVEL_SEQUENCE_PATH },
             // UE's UNiagaraSystem with its emitters embedded (Engine/Assets/Serialization/VFXSystem.hpp).
             /* VFXSystem            */ { KindName( ContentKind::VFXSystem ), ".dfx", &P::VFX_PATH },
             // UE's fractured UGeometryCollection: a DFRC payload in the asset envelope
             // (Destruction/FractureFormat.hpp).
             /* Fracture             */ { KindName( ContentKind::Fracture ), ".dfrac", &P::FRACTURE_PATH },
             // UE's UWaterWavesAsset: a seeded Gerstner generator (Engine/Assets/Serialization/WaterWaves.hpp).
             /* WaterWaves           */ { KindName( ContentKind::WaterWaves ), ".dwaves", &P::WATER_WAVES_PATH },
             /* WaterLiquid          */ { KindName( ContentKind::WaterLiquid ), ".deliquid", &P::WATER_LIQUIDS_PATH },
             // UE's UInputAction and UInputMappingContext (Engine/Assets/Serialization/InputAssets.hpp).
             /* InputAction          */ { KindName( ContentKind::InputAction ), ".deinputaction", &P::INPUT_PATH },
             /* InputMappingContext  */ { KindName( ContentKind::InputMappingContext ), ".deinputcontext", &P::INPUT_PATH },
             // UE's UPhysicsAsset: a DPHA payload in the asset envelope (Physics/PhysicsAssetFormat.hpp).
             /* PhysicsAsset         */ { KindName( ContentKind::PhysicsAsset ), ".dephysasset", &P::PHYSICS_ASSET_PATH },
             // UE's USoundWave: a text asset naming its imported audio source beside it (SoundAsset.hpp). Under
             // the assets root, as a texture is: a sound sits beside whatever uses it.
             /* Sound                */ { KindName( ContentKind::Sound ), ".desound", &P::ASSETS_PATH },
             // UE's UNiagaraDataChannel: a payload layout gameplay writes and emitters spawn from
             // (Engine/Assets/Serialization/VFXDataChannel.hpp).
             /* VFXDataChannel       */ { KindName( ContentKind::VFXDataChannel ), ".dfxch", &P::VFX_PATH },
             // UE's ULandscapeGrassType: the varieties a landscape layer info grows
             // (Engine/Assets/Serialization/LandscapeGrassType.hpp).
             /* LandscapeGrassType   */ { KindName( ContentKind::LandscapeGrassType ), ".degrasstype", &P::LANDSCAPE_GRASS_TYPE_PATH },
             // UE's UMaterialParameterCollection: named world values with defaults
             // (Engine/Assets/Serialization/WorldParameters.hpp).
             /* WorldParameters      */ { KindName( ContentKind::WorldParameters ), ".dworldparams", &P::WORLD_PARAMETERS_PATH },
             // One weather as data (Engine/Assets/Serialization/WeatherPreset.hpp, WTH-STATE).
             /* WeatherPreset        */ { KindName( ContentKind::WeatherPreset ), ".dweatherpreset", &P::WEATHER_PATH },
             // UE's UNiagaraEffectType: the scalability a family of systems shares
             // (Engine/Assets/Serialization/VFXEffectType.hpp).
             /* VFXEffectType        */ { KindName( ContentKind::VFXEffectType ), ".dfxtype", &P::VFX_PATH },
             // UE's UStateTree: the authored tree an AI controller runs (Engine/AI/StateTree/StateTree.hpp). Under
             // the assets root, as a sound is: a tree sits beside the AI that runs it.
             /* StateTree            */ { KindName( ContentKind::StateTree ), ".dstatetree", &P::ASSETS_PATH },
             // UE USubsurfaceProfile: one Burley subsurface profile a material names (Engine/Assets/Serialization/
             // SubsurfaceProfile.hpp, SSS-PROFILE). Under the assets root, beside the materials that name it.
             /* SubsurfaceProfile    */ { KindName( ContentKind::SubsurfaceProfile ), ".dsssprofile", &P::ASSETS_PATH },
             // UE's UNiagaraScript of Usage Module (Engine/VFX/VFXModuleFormat.hpp). Rooted in the project's VFX
             // folder, so ScanRootsOf also walks the engine content mount's VFX folder: the engine's module
             // library (Editor/Resources/Engine/VFX/Modules) and a project's own modules are one list, as UE's
             // /Niagara and /Game mounts are.
             /* VFXModule            */ { KindName( ContentKind::VFXModule ), ".dfxmod", &P::VFX_PATH },
             // UE UTextureLightProfile: one IES photometric profile a local light names (Engine/Assets/
             // Serialization/IesProfile.hpp), imported from a `.ies` beside it (Editor/Import/IesProfileImporter).
             /* IesProfile           */ { KindName( ContentKind::IesProfile ), ".dies", &P::ASSETS_PATH },
             // A baked sparse volume (UE USparseVolumeTexture, Engine/Assets/SparseVolume.hpp): a simulated smoke
             // / fire grid as bricks + page table, imported from a `.vol` beside it; a
             // HeterogeneousVolumeComponent names it by handle.
             /* SparseVolume         */ { KindName( ContentKind::SparseVolume ), ".dsvol", &P::ASSETS_PATH },
             // A game's typed data asset (UE UPrimaryDataAsset, Engine/Assets/Serialization/DataAsset.hpp): a
             // reflected struct a game module registers by name (DataAssetTypeRegistry), one kind for all of them.
             /* DataAsset            */ { KindName( ContentKind::DataAsset ), ".dasset", &P::ASSETS_PATH },
        } };
    }

    inline const ContentKindSpec& KindSpec( ContentKind kind )
    {
        // A function-local static rather than a namespace-scope one, for `AssetPathIndex`'s reason:
        // the rows hold references into `Constants::Path`'s derived storage, which is itself an inline
        // variable, and first-use construction is the one spelling with no initialisation order to get
        // wrong.
        static const std::array<ContentKindSpec, CONTENT_KIND_COUNT> kinds = ContentKinds();
        return kinds[static_cast<std::size_t>( kind )];
    }

    // THE ROOTS A KIND IS FOUND UNDER — the one home of that list (UE mounts /Engine beside /Game in every
    // project). A kind rooted in the project's assets tree is walked there AND at the same place under the
    // engine's content mount (Constants::Path::ENGINE_CONTENT_PATH), so engine assets a project never copied
    // — the built-in humanoid's skeleton — are in every project's registry, the sandbox's included. The mount
    // is its own tree, never the sandbox's assets root, so the two roots are always distinct. A kind rooted
    // elsewhere (the engine's shaders, already engine-shared) has its root plus, when it names one, the
    // project's root (ContentKindSpec::ProjectRoot, UE's /Project shader mapping). With no project open that
    // root is empty and is not walked: no project, no project content.
    inline std::vector<std::filesystem::path> ScanRootsOf( const ContentKindSpec& spec )
    {
        namespace fs = std::filesystem;
        std::vector<fs::path> roots;
        if ( spec.StatedOnly() )
            return roots;
        roots.push_back( *spec.Root );

        // Trailing separators leave an empty last component that lexically_relative would carry along.
        const auto Trimmed = []( const fs::path& p )
        {
            const fs::path normal = p.lexically_normal();
            return normal.has_filename() ? normal : normal.parent_path();
        };
        const fs::path assets = Trimmed( Constants::Path::ASSETS_PATH );
        const fs::path rel    = Trimmed( *spec.Root ).lexically_relative( assets );
        if ( rel.empty() || *rel.begin() == ".." )
        {
            if ( spec.ProjectRoot != nullptr && !spec.ProjectRoot->empty() )
                roots.push_back( *spec.ProjectRoot );
            return roots;
        }

        const fs::path engine = Trimmed( rel == "." ? fs::path( Constants::Path::ENGINE_CONTENT_PATH )
                                                    : Constants::Path::ENGINE_CONTENT_PATH / rel );
        roots.push_back( engine / "" );
        return roots;
    }
} // namespace Common::Content
