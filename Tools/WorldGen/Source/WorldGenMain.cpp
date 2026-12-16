#include "WorldGenMain.hpp"

#include "WorldBuild.hpp"
#include "RecipeFiles.hpp"
#include "StressRecipe.hpp"
#include "SettingsCanonical.hpp"

#include <Engine/Core/Serialize/ExternalEntities.hpp>
#include <Engine/Core/Serialize/WorldPartitionConversion.hpp>
#include <Engine/Core/Serialize/WorldPartitionRules.hpp>
#include <Engine/Core/Serialize/SceneDependencies.hpp>
#include <LandscapeCore/Public/LandscapeTileFiles.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/ContentKinds.hpp>
#include <Common/Content/MeshBinaryHeader.hpp>
#include <Common/Content/TextAssetHeader.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Common/Project/ProjectFormat.hpp>

#include <Common/Json/Json.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <string_view>
#include <span>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <map>
#include <ostream>
#include <Common/Json/ReadWrite.hpp>

namespace Desert::WorldGen
{
    namespace
    {
        // THE SHIPPED PRESETS, NAMED IN CODE. The world-scale scene is an instrument, and an instrument
        // whose dimensions are typed on the command line each time is a different instrument every time.
        // Two numbers only ever move together with a new name.
        // What a preset builds: primitive-cube buildings, corpus props, a seeded landscape with grass and
        // foliage (WG-1), or the 64 km stress world (WP-STRESS-FLY). The last two are made from the project's
        // recipe file (RecipeFiles.hpp), which states their size: Cells / PerCell / CellSizeCm are then unused.
        enum class PresetKind
        {
            Grid,
            Corpus,
            Landscape,
            Stress,
        };

        struct Preset
        {
            const char* Key;
            const char* SceneName;
            int         Cells;
            int         PerCell;
            int         CellSizeCm;
            // Furnished from the project's corpus list (WorldCorpus.json) instead of primitive-cube buildings, in
            // districts of this many cells per side (WorldSpec::DistrictCells).
            PresetKind Kind;
            int  DistrictCells;
            // A recipe preset's suite twin: tiles a side and city blocks a side over the recipe's (0 = the recipe's).
            int RecipeTiles  = 0;
            int RecipeBlocks = 0;
        };

        // The loading range a --partition world gets when none is passed: the 768 m radius the `world` preset's
        // sizing argument is made against (below).
        constexpr int kDefaultLoadingRangeCm = 76800;

        // `world` is the acceptance instrument. 32 x 32 cells of 256 m is 8192 m on a side - ten and a
        // half times the 768 m load radius UE's own example uses, so the resident set is about 29 of 1024
        // cells (~2.8 %). A world smaller than a few multiples of the radius is not a world: everything is
        // resident all the time and the streaming question cannot even be asked.
        //
        // `smoke` is what the test suite generates. Same code path, same arithmetic, four cells - small
        // enough that a suite can build it, parse it and round-trip it several times per run.
        //
        // `corpus` is the streaming-memory instrument (WP14): 16 x 16 cells of 20 m in districts of 4 x 4 cells
        // (80 m), each district furnished from ONE theme of
        // real tracked assets, so a flight along a row crosses themes and resident asset memory has
        // something to rise and fall with. Cells are small because the corpus meshes are probes (tens of
        // centimetres to a couple of metres) - a 256 m tile would hold them as specks. The flight that measures
        // it runs along a district row's centre line with --loading-range 3000: a range of half a district or more
        // reaches the neighbouring row, whose themes are shifted by one (the stripes are diagonal), and every
        // theme is then resident along the whole row - measured at 4000 (WP14b f6). `corpus-smoke` is its
        // suite-sized twin: same content table, four cells.
        constexpr Preset kPresets[] = {
             { "world", "World Grid 8 km", 32, 48, 25600, PresetKind::Grid, 1 },
             { "smoke", "World Grid Smoke", 2, 6, 25600, PresetKind::Grid, 1 },
             { "corpus", "World Corpus Flight", 16, 9, 2000, PresetKind::Corpus, 4 },
             { "corpus-smoke", "World Corpus Smoke", 2, 4, 2000, PresetKind::Corpus, 1 },
             // `landscape` is the grass/foliage instrument (WG-1): the project's WorldLandscape.json states its tiles,
             // spacing, layers and foliage types. `landscape-smoke` is its 2 x 2 suite twin.
             { "landscape", "World Landscape Meadow", 0, 0, 0, PresetKind::Landscape, 1, 0, 0 },
             { "landscape-smoke", "World Landscape Smoke", 0, 0, 0, PresetKind::Landscape, 1, 2, 0 },
             // `stress64` is the large-world flight instrument (WP-STRESS-FLY): the project's WorldStress.json - a
             // 32 x 32 tile landscape of 52 km, a city of partitioned prefab blocks, a field, the flyer and the LWC
             // probe. `stress64-smoke` is its suite twin: 4 x 4 tiles, the 2 x 2 blocks nearest the centre.
             { "stress64", "World Stress 64 km", 0, 0, 0, PresetKind::Stress, 1, 0, 0 },
             { "stress64-smoke", "World Stress Smoke", 0, 0, 0, PresetKind::Stress, 1, 4, 2 },
        };

        const Preset* FindPreset( const std::string& key )
        {
            for ( const auto& p : kPresets )
                if ( key == p.Key )
                    return &p;
            return nullptr;
        }

        std::string Usage()
        {
            std::string presets;
            for ( const auto& p : kPresets )
                presets += std::string( presets.empty() ? "" : ", " ) + p.Key;
            return "usage: WorldGen --out <scene.desce> [--preset <" + presets +
                   ">] [--assets <dir>] [--project <dir>] [--engine-dir <dir>] [--cells N] [--per-cell N] "
                   "[--cell-size CM] [--seed N] "
                   "[--name <scene name>] [--partition [--partition-cell CM] [--loading-range CM]] [--min-free-gb N] "
                   "[--verify]";
        }

        // ONE FIELD OF A .demat, NAMED AS A TYPE. The generator needs a material's identity and nothing
        // else, and the rest of the file rides in an unknown-key carrier - so this reads the number as a uint64_t
        // through the parser, rather than through rfl::Generic's to_int()/to_double(), both of which are
        // the wrong shape for this value: to_int() truncated 6418972230554417713 to 155908657 in the first
        // run of this tool, and to_double() would round every handle above 2^53. Same defect
        // SceneSerializer.cpp:159 names for SplashSprite, met again on the way in.
        // A texture slot of a .demat, as the material states it: the texture's header GUID and its path.
        struct TextureSlotIdentity
        {
            std::string Name;
            std::string Guid;
            std::string Path;
        };

        struct MaterialIdentityOnly
        {
            std::optional<Common::Content::TextAssetHeaderSerialized> Header;
            // Read so every texture the material binds is checked to exist and to BE the texture its slot
            // names: a missing texture draws as the default white, which in a memory instrument is a
            // measurement of nothing that looks like a measurement of something.
            std::optional<std::vector<TextureSlotIdentity>> Textures;
            // Everything else a material states: not this tool's to read, carried so the strict read
            // accepts it instead of refusing the file for keys it was never asked about.
            Common::Json::KeyedValues Rest;
        };

        // The material's own file is the only place its identity is written down, so the generator READS
        // it rather than carrying a copy of the number. A hard-coded GUID here would be a second statement
        // of an asset's identity and would go stale silently the day the material is re-imported -
        // MaterialIdentity's corpus rule is exactly that check, one level out.
        // What any header-reading caller outside the engine may ask: record what the file states, judged by
        // the build that loads the body (AssetHeaderReadContext::RecordOnly - this tool links Common only).
        const Common::Content::AssetHeaderReadContext kRecordOnly{ {}, true };

        // THE ONE SPELLING OF A CONTENT REFERENCE: "assets:<path under the assets root>" (Common::AssetHandle::
        // StableKeyForPath, UE's /Game/... package path). Every asset this tool reads or writes into a scene is
        // named so - a bare root-relative spelling is refused, naming the reference, never joined to a guessed root.
        constexpr std::string_view kAssetsScheme = "assets:";

        Common::ResultStr<std::filesystem::path> AssetsKeyFile( const std::filesystem::path& assetsRoot,
                                                                const std::string& key, const std::string& where )
        {
            if ( !key.starts_with( kAssetsScheme ) || key.size() == kAssetsScheme.size() )
                return Common::MakeError<std::filesystem::path>(
                     where + " names '" + key + "', not an assets: path - the generator cannot resolve it" );
            return Common::MakeSuccess( ( assetsRoot / key.substr( kAssetsScheme.size() ) ).lexically_normal() );
        }

        // A texture slot's file, resolved and checked against the GUID the slot states.
        Common::BoolResultStr CheckTextureSlot( const std::filesystem::path& assetsRoot,
                                                const std::string& material, const TextureSlotIdentity& slot )
        {
            const std::string where = "material '" + material + "' slot '" + slot.Name + "'";
            // An UNBOUND slot states neither (the shader samples its default); half a reference is a defect.
            if ( slot.Path.empty() && slot.Guid.empty() )
                return Common::MakeSuccess( true );
            const auto resolved = AssetsKeyFile( assetsRoot, slot.Path, where );
            if ( !resolved )
                return Common::MakeError<bool>( resolved.GetError() );
            const auto& file   = resolved.GetValue();
            const auto header = Common::Content::ReadAssetHeader( file, kRecordOnly );
            if ( !header )
                return Common::MakeError<bool>( where + " texture '" + file.generic_string() +
                                                "': " + header.GetError() );
            if ( header.GetValue().Kind != Common::Content::ContentKind::Texture )
                return Common::MakeError<bool>( where + " texture '" + file.generic_string() +
                                                "' is not a texture file" );
            const std::string stated = Common::Content::AssetGuidToText( header.GetValue().Guid );
            if ( stated != slot.Guid )
                return Common::MakeError<bool>( where + " states GUID " + slot.Guid + " but '" +
                                                file.generic_string() + "' is " + stated );
            return Common::MakeSuccess( true );
        }

        Common::ResultStr<MaterialRef> LoadMaterial( const std::filesystem::path& assetsRoot,
                                                     const std::string&           relative )
        {
            const auto file = AssetsKeyFile( assetsRoot, relative, "material" );
            if ( !file )
                return Common::MakeError<MaterialRef>( file.GetError() );
            const auto text = Common::Utils::FileSystem::ReadFileContent( file.GetValue() );
            if ( !text.IsSuccess() )
                return Common::MakeError<MaterialRef>( "material '" + relative + "': " + text.GetError() );

            const auto parsed = Common::Json::Read<MaterialIdentityOnly>( text.GetValue() );
            if ( !parsed )
                return Common::MakeError<MaterialRef>( "material '" + relative +
                                                       "' states no readable header: " + parsed.GetError() );
            const auto& header = parsed.GetValue().Header;
            if ( !header )
                return Common::MakeError<MaterialRef>( "material '" + relative + "' has no header" );
            const auto guid = Common::Content::AssetGuidFromText( header->Guid );
            if ( !guid || guid.GetValue().IsNull() )
                return Common::MakeError<MaterialRef>( "material '" + relative + "' states no GUID" );

            for ( const auto& slot : parsed.GetValue().Textures.value_or( std::vector<TextureSlotIdentity>{} ) )
            {
                const auto checked = CheckTextureSlot( assetsRoot, relative, slot );
                if ( !checked )
                    return Common::MakeError<MaterialRef>( checked.GetError() );
            }

            // A scene names a material by its header GUID's text (SCNE 27); the loader folds it to a handle.
            return Common::MakeSuccess<MaterialRef>(
                 { relative, Common::Content::AssetGuidToText( guid.GetValue() ) } );
        }

        // THE WORLD'S PALETTE. Four untextured colours for the buildings and the one textured material
        // this repository owns for the ground.
        //
        // WHY SO FEW, SAID OUT LOUD: the whole project ships three textures and one non-terrain material
        // that names one of them. So this scene can reproduce the DRAW-CALL and START-UP halves of the
        // programme and cannot, today, reproduce the texture-memory half (step 5) - there is not enough
        // distinct texture data in the tree to fill a budget with. The palette is a parameter of this
        // function and not a constant inside the generator precisely so that the day textured materials
        // exist, this list grows and the world is regenerated, with no change to the generator.
        constexpr const char* kBuildingMaterials[] = {
             "assets:Materials/CB_White.demat",
             "assets:Materials/CB_Orange.demat",
             "assets:Materials/CB_Green.demat",
             "assets:Materials/CB_Red.demat",
        };
        constexpr const char* kGroundMaterial = "assets:Materials/M_CheckerFloor.demat";

        // A mesh file, read for what a scene must state about it: its header GUID (SCNE 28), its kind, and the
        // bounds it states (to seat it on the ground). Two on-disk forms are tracked and both are read here: an
        // AF1 envelope (`DAST`, bounds in its Meta section) and a cooked render file
        // (`DESTMESH` v3, bounds in its header - the Cooked/Meshes/*.skmesh probes). Kind and GUID come from
        // ReadAssetHeader, which sniffs both - the same entry point the registry cook reads identity through.
        // Every failure names the file: no asset is a refusal, never a stand-in.
        Common::ResultStr<MeshRef> LoadMesh( const std::filesystem::path& assetsRoot, const std::string& relative,
                                             bool skinned )
        {
            const auto resolved = AssetsKeyFile( assetsRoot, relative, "mesh" );
            if ( !resolved )
                return Common::MakeError<MeshRef>( resolved.GetError() );
            const auto&       file   = resolved.GetValue();
            const std::string where  = "mesh '" + relative + "' (" + file.generic_string() + ")";
            const auto        header = Common::Content::ReadAssetHeader( file, kRecordOnly );
            if ( !header )
                return Common::MakeError<MeshRef>( where + ": " + header.GetError() );
            const auto expected =
                 skinned ? Common::Content::ContentKind::SkinnedMesh : Common::Content::ContentKind::StaticMesh;
            if ( header.GetValue().Kind != expected )
                return Common::MakeError<MeshRef>( where + " is not a " + ( skinned ? "skinned" : "static" ) +
                                                   " mesh file" );
            if ( header.GetValue().Guid.IsNull() )
                return Common::MakeError<MeshRef>( where + " states no GUID" );

            const auto bytes = Common::Utils::FileSystem::ReadFileContent( file );
            if ( !bytes )
                return Common::MakeError<MeshRef>( where + ": " + bytes.GetError() );
            std::optional<std::array<float, 3>> lowest;
            std::optional<std::array<float, 3>> highest;
            if ( const auto cooked = Common::Content::ReadMeshHeaderBounds( bytes.GetValue() ) )
            {
                if ( cooked->Bounds )
                {
                    lowest  = std::array<float, 3>{ cooked->Bounds->Min[0], cooked->Bounds->Min[1],
                                                    cooked->Bounds->Min[2] };
                    highest = std::array<float, 3>{ cooked->Bounds->Max[0], cooked->Bounds->Max[1],
                                                    cooked->Bounds->Max[2] };
                }
            }
            else
            {
                const auto envelope = Common::Content::ReadAssetEnvelope(
                     std::as_bytes( std::span( bytes.GetValue().data(), bytes.GetValue().size() ) ), kRecordOnly );
                if ( !envelope )
                    return Common::MakeError<MeshRef>( where + ": " + envelope.GetError() );
                for ( const auto& section : envelope.GetValue().Sections )
                {
                    if ( section.Tag != Common::Content::EnvelopeSection::Meta )
                        continue;
                    const auto meta = Common::Content::DecodeEnvelopeMeta( section.Bytes );
                    if ( !meta )
                        return Common::MakeError<MeshRef>( where + " Meta: " + meta.GetError() );
                    if ( meta.GetValue().Bounds )
                    {
                        lowest  = meta.GetValue().Bounds->Lo;
                        highest = meta.GetValue().Bounds->Hi;
                    }
                }
            }
            if ( !lowest || !highest )
                return Common::MakeError<MeshRef>( where +
                                                   " states no bounds, so there is nothing to seat it by" );

            MeshRef mesh;
            mesh.Path       = relative;
            mesh.Guid       = Common::Content::AssetGuidToText( header.GetValue().Guid );
            mesh.Skinned    = skinned;
            mesh.BaseLiftCm = -( *lowest )[1];
            mesh.HiYCm      = ( *highest )[1];
            mesh.LoXCm      = ( *lowest )[0];
            mesh.HiXCm      = ( *highest )[0];
            mesh.LoZCm      = ( *lowest )[2];
            mesh.HiZCm      = ( *highest )[2];
            return Common::MakeSuccess( std::move( mesh ) );
        }

        // THE CORPUS THE `corpus` PRESETS ARE FURNISHED FROM IS THE PROJECT'S OWN LIST, <project>/WorldCorpus.json
        // (kCorpusFileName) - the generator names no asset. The streaming-memory instrument is furnished from the
        // suite data project (Desert/Tests/Data/WorldCorpus.json: the skinned and static probes), meshes spelled
        // relative to the project root, materials relative to the assets root (--assets), as its scenes spell
        // them.
        //
        // THEMES ARE CHOSEN FOR WHAT A CELL DEPARTURE CAN FREE (WP13 handover): skinned meshes and
        // custom-shader materials are HLOD-excluded, so their meshes, skeletons, materials and textures are
        // rooted only by the cell that holds them. A static lit prop is the control - its mesh and material an
        // Instancing HLOD keeps resident after the cell leaves.
        constexpr const char* kCorpusFileName = "WorldCorpus.json";
        // A corpus list that cannot be read: the path, then the reader's own reason.
        constexpr std::string_view kCorpusListRefusal = "corpus list '{}': {}";

        struct CorpusProp
        {
            std::string Theme;
            std::string Mesh;
            bool        Skinned = false;
            std::string Material;
            int         ScalePercent = 100;
        };

        struct CorpusList
        {
            std::vector<CorpusProp> Props;
        };

        // The table, resolved: one theme per distinct Theme name in first-appearance order, every file read
        // once. Fails on the first asset that does not resolve, naming it.
        Common::ResultStr<std::vector<PropTheme>> LoadCorpusThemes( const std::filesystem::path& projectRoot,
                                                                    const std::filesystem::path& assetsRoot )
        {
            const std::filesystem::path listPath = projectRoot / kCorpusFileName;
            const auto                  text     = Common::Utils::FileSystem::ReadFileContent( listPath );
            if ( !text.IsSuccess() )
                return Common::MakeError<std::vector<PropTheme>>(
                     std::format( kCorpusListRefusal, listPath.generic_string(), text.GetError() ) );
            const auto list = Common::Json::Read<CorpusList>( text.GetValue() );
            if ( !list )
                return Common::MakeError<std::vector<PropTheme>>(
                     std::format( kCorpusListRefusal, listPath.generic_string(), list.GetError() ) );
            if ( list.GetValue().Props.empty() )
                return Common::MakeError<std::vector<PropTheme>>(
                     std::format( "corpus list '{}' names no prop", listPath.generic_string() ) );

            std::vector<PropTheme> themes;
            for ( const auto& row : list.GetValue().Props )
            {
                auto mesh = LoadMesh( assetsRoot, row.Mesh, row.Skinned );
                if ( !mesh )
                    return Common::MakeError<std::vector<PropTheme>>( mesh.GetError() );
                auto material = LoadMaterial( assetsRoot, row.Material );
                if ( !material )
                    return Common::MakeError<std::vector<PropTheme>>( material.GetError() );

                auto theme = std::find_if( themes.begin(), themes.end(),
                                           [&]( const PropTheme& t ) { return t.Name == row.Theme; } );
                if ( theme == themes.end() )
                    theme = themes.insert( themes.end(), PropTheme{ row.Theme, {} } );
                theme->Props.push_back( { mesh.GetValue(), material.GetValue(), row.ScalePercent } );
            }
            return Common::MakeSuccess( std::move( themes ) );
        }

        // ---- The recipe presets: `landscape` (WG-1) and `stress64` (WP-STRESS-FLY) ---------------------------
        // Their content is the project's recipe file (WorldLandscape.json / WorldStress.json, RecipeFiles.hpp),
        // read by one reader; the generator names no asset.

        struct LayerInfoOnly
        {
            std::optional<Common::Content::TextAssetHeaderSerialized> Header;
            std::optional<std::string>                                LayerName;
            std::optional<float>                                      Hardness;
            std::optional<bool>                                       NoWeightBlend;
            Common::Json::KeyedValues                                 Rest;
        };

        // The scene spells an asset handle {Guid, Path relative to the assets root} (the saver's form).
        std::string HandlePath( const std::string& key )
        {
            return key.substr( kAssetsScheme.size() );
        }

        Common::ResultStr<LandscapeLayerRef> LoadLayer( const std::filesystem::path& assets, const std::string& key )
        {
            const auto file = AssetsKeyFile( assets, key, "landscape layer" );
            if ( !file )
                return Common::MakeError<LandscapeLayerRef>( file.GetError() );
            const auto text = Common::Utils::FileSystem::ReadFileContent( file.GetValue() );
            if ( !text )
                return Common::MakeError<LandscapeLayerRef>( "layer '" + key + "': " + text.GetError() );
            const auto parsed = Common::Json::Read<LayerInfoOnly>( text.GetValue() );
            if ( !parsed )
                return Common::MakeError<LandscapeLayerRef>( "layer '" + key + "': " + parsed.GetError() );
            const auto& info = parsed.GetValue();
            if ( !info.Header || !info.LayerName || info.LayerName->empty() )
                return Common::MakeError<LandscapeLayerRef>( "layer '" + key + "' states no header or LayerName" );
            const auto guid = Common::Content::AssetGuidFromText( info.Header->Guid );
            if ( !guid || guid.GetValue().IsNull() )
                return Common::MakeError<LandscapeLayerRef>( "layer '" + key + "' states no GUID" );
            return Common::MakeSuccess<LandscapeLayerRef>( { Common::Content::AssetGuidToText( guid.GetValue() ),
                                                             HandlePath( key ), *info.LayerName,
                                                             info.Hardness.value_or( 0.5f ),
                                                             info.NoWeightBlend.value_or( false ) } );
        }

        Common::ResultStr<FoliageTypeRef> LoadFoliageType( const std::filesystem::path& assets, const std::string& key )
        {
            const auto file = AssetsKeyFile( assets, key, "foliage type" );
            if ( !file )
                return Common::MakeError<FoliageTypeRef>( file.GetError() );
            const auto header = Common::Content::ReadAssetHeader( file.GetValue(), kRecordOnly );
            if ( !header )
                return Common::MakeError<FoliageTypeRef>( "foliage type '" + key + "': " + header.GetError() );
            return Common::MakeSuccess<FoliageTypeRef>(
                 { Common::Content::AssetGuidToText( header.GetValue().Guid ), HandlePath( key ) } );
        }

        // The landscape half of a recipe resolved against the assets root: the material, the three layers and
        // the foliage types, each read from its own file.
        Common::ResultStr<LandscapeContent> LoadLandscapeContent( const std::filesystem::path&           assets,
                                                                  const Tools::WorldGen::StressRecipe& recipe )
        {
            LandscapeContent content;
            auto             material = LoadMaterial( assets, recipe.LandscapeMaterial );
            if ( !material )
                return Common::MakeError<LandscapeContent>( material.GetError() );
            content.Material = material.ExtractValue();
            for ( const auto& [key, into] : { std::pair{ &recipe.DirtLayer, &content.Dirt },
                                              std::pair{ &recipe.GrassLayer, &content.Grass },
                                              std::pair{ &recipe.DryLayer, &content.Dry } } )
            {
                auto layer = LoadLayer( assets, *key );
                if ( !layer )
                    return Common::MakeError<LandscapeContent>( layer.GetError() );
                *into = layer.ExtractValue();
            }
            for ( const auto& [keys, into] : { std::pair{ &recipe.Meadow, &content.Meadow },
                                               std::pair{ &recipe.Trees, &content.Trees } } )
                for ( const auto& key : *keys )
                {
                    auto type = LoadFoliageType( assets, key );
                    if ( !type )
                        return Common::MakeError<LandscapeContent>( type.GetError() );
                    into->push_back( type.ExtractValue() );
                }
            return Common::MakeSuccess( std::move( content ) );
        }

        // What a prefab states about how its instances stream (PrefabData::RuntimeBehavior): the stress city is
        // made of partitioned instances (UE Level Instance, Partitioned), expanded by the cook - a prefab that does
        // not say so would put a whole block in one cell, and the flight would measure that instead.
        struct PrefabBehaviorOnly
        {
            std::optional<Common::Content::TextAssetHeaderSerialized> Header;
            std::optional<std::string>                                RuntimeBehavior;
            Common::Json::KeyedValues                                 Rest;
        };

        constexpr std::string_view kPartitionedBehavior = "Partitioned";

        Common::BoolResultStr CheckCityPrefab( const std::filesystem::path& assets, const std::string& key )
        {
            const auto file = AssetsKeyFile( assets, key, "city prefab" );
            if ( !file )
                return Common::MakeError<bool>( file.GetError() );
            const auto header = Common::Content::ReadAssetHeader( file.GetValue(), kRecordOnly );
            if ( !header )
                return Common::MakeError<bool>( "city prefab '" + key + "': " + header.GetError() );
            if ( header.GetValue().Kind != Common::Content::ContentKind::Prefab )
                return Common::MakeError<bool>( "city prefab '" + key + "' is not a prefab file" );
            const auto parsed = Common::Json::ReadFile<PrefabBehaviorOnly>( file.GetValue() );
            if ( !parsed )
                return Common::MakeError<bool>( "prefab '" + key + "': " + parsed.GetError() );
            if ( parsed.GetValue().RuntimeBehavior.value_or( std::string() ) != kPartitionedBehavior )
                return Common::MakeError<bool>( "prefab '" + key + "' states RuntimeBehavior '" +
                                                parsed.GetValue().RuntimeBehavior.value_or( "<none>" ) + "', not '" +
                                                std::string( kPartitionedBehavior ) + "'" );
            return Common::MakeSuccess( true );
        }

        Common::BoolResultStr CheckScript( const std::filesystem::path& assets, const std::string& key )
        {
            const auto file = AssetsKeyFile( assets, key, "flyer script" );
            if ( !file )
                return Common::MakeError<bool>( file.GetError() );
            std::error_code error;
            if ( !std::filesystem::is_regular_file( file.GetValue(), error ) )
                return Common::MakeError<bool>( "flyer script '" + key + "' (" + file.GetValue().generic_string() +
                                                ") does not exist" );
            return Common::MakeSuccess( true );
        }

        // The rect clipped to the square of edge @p extentCm centred on the origin (a smoke twin's smaller map).
        Tools::WorldGen::RectCm ClipToExtent( Tools::WorldGen::RectCm r, int64_t extentCm )
        {
            const int64_t half = extentCm / 2;
            r.MinX             = std::max( r.MinX, -half );
            r.MinZ             = std::max( r.MinZ, -half );
            r.MaxX             = std::min( r.MaxX, half );
            r.MaxZ             = std::min( r.MaxZ, half );
            return r;
        }

        // THE PLAN OF THE FILE AS WRITTEN, not of the tree in memory: the text is parsed back the way the loader
        // parses it - read back through the loader's join of the header and its entity files - so what is
        // reported is what a load of this file will partition. 0, or 7 when the file does not read back.
        int ReportPartition( const std::string& outPath, std::ostream& out, std::ostream& err )
        {
            const auto joined = Core::ExternalEntities::ReadSceneFileText( outPath );
            if ( !joined )
            {
                err << "WorldGen: the written scene does not read back: " << joined.GetError() << "\n";
                return 7;
            }
            const auto parsed = Common::Json::Read<Core::SceneSerialized>( joined.GetValue() );
            if ( !parsed )
            {
                err << "WorldGen: the written scene does not parse back: " << parsed.GetError() << "\n";
                return 7;
            }
            if ( !parsed.GetValue().WorldPartition.has_value() )
            {
                err << "WorldGen: the written scene parses back without its WorldPartition block\n";
                return 7;
            }
            const auto& scene = parsed.GetValue();
            const auto  plan  = Core::Rules::PlanWorldPartition( scene.Entities, *scene.WorldPartition );
            out << "  partition    : " << Core::Rules::SummarisePartition( plan, *scene.WorldPartition ) << "\n";
            // What the planner found wrong in the world it just wrote (a record of a component no started module
            // registers, a value of the wrong type), named as every place that plans a world names it.
            if ( const std::string issues =
                      Core::Rules::ReportPlanIssues( plan, std::filesystem::path( outPath ).generic_string() );
                 !issues.empty() )
                err << "WorldGen: " << issues << "\n";
            if ( plan.MaxLevelComposite != Core::Rules::kNoRecord && plan.MaxLevel > 0 )
            {
                const auto& anchor = scene.Entities[plan.Composites[plan.MaxLevelComposite].Anchor];
                out << "  widest       : '" << anchor.Tag.value_or( "Entity" ) << "' went up to level "
                    << plan.MaxLevel << "\n";
            }
            // Named, up to a screenful; the count is in the summary line above.
            constexpr std::size_t kNamed = 16;
            for ( std::size_t index = 0; index < plan.AlwaysLoaded.size() && index < kNamed; ++index )
            {
                const auto& held = plan.Composites[plan.AlwaysLoaded[index]];
                const auto& who =
                     scene.Entities[held.Because != Core::Rules::kNoRecord ? held.Because : held.Anchor];
                out << "  always-loaded: '" << who.Tag.value_or( "Entity" ) << "' ("
                    << ( held.Reason == Core::Rules::AlwaysLoadedReason::Component    ? "component"
                         : held.Reason == Core::Rules::AlwaysLoadedReason::Author     ? "author"
                         : held.Reason == Core::Rules::AlwaysLoadedReason::NoFit      ? "no fit"
                         : held.Reason == Core::Rules::AlwaysLoadedReason::Persistent ? "persistent"
                                                                                      : "no grid" )
                    << ")\n";
            }
            if ( plan.AlwaysLoaded.size() > kNamed )
                out << "  always-loaded: ... and " << plan.AlwaysLoaded.size() - kNamed << " more\n";
            return 0;
        }

        // What a recipe preset run was asked for, after the argument checks.
        struct RecipeRun
        {
            const Preset*                       Chosen = nullptr;
            std::string                         Name;
            uint32_t                            Seed = 1u;
            std::filesystem::path               Assets;
            std::string                         ProjectRoot;
            std::string                         OutPath;
            bool                                Partition = false; // landscape only: the stress world always is
            std::optional<int>                  PartitionCell;
            std::optional<int>                  LoadingRange;
            std::optional<int>                  Tiles;     // --cells: tiles a side, over the preset's
            std::optional<int>                  MinFreeGb; // stress only
            bool                                Verify = false;
        };

        constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull; // `df -g`'s unit

        int RunRecipeWorld( const RecipeRun& run, std::ostream& out, std::ostream& err )
        {
            namespace fs       = std::filesystem;
            const bool  stress = run.Chosen->Kind == PresetKind::Stress;
            const auto& outPath = run.OutPath;

            auto read = stress ? Tools::WorldGen::ReadStressRecipe( run.ProjectRoot )
                               : Tools::WorldGen::ReadLandscapeRecipe( run.ProjectRoot );
            if ( !read )
            {
                err << "WorldGen: " << read.GetError() << "\n";
                return 3;
            }
            Tools::WorldGen::StressRecipe recipe = read.ExtractValue();
            // The suite twin: the preset's smaller map, everything else the project's recipe.
            const int tiles = run.Tiles.value_or( run.Chosen->RecipeTiles );
            if ( tiles > 0 )
            {
                if ( stress )
                {
                    auto shrunk = Tools::WorldGen::ShrinkStressRecipe( recipe, tiles, run.Chosen->RecipeBlocks );
                    if ( !shrunk )
                    {
                        err << "WorldGen: " << shrunk.GetError() << "\n";
                        return 3;
                    }
                    recipe = shrunk.ExtractValue();
                }
                else
                {
                    recipe.TilesPerSide = tiles;
                    recipe.Field        = ClipToExtent( recipe.Field, Tools::WorldGen::LandscapeExtentCm( recipe ) );
                }
            }

            auto landscape = LoadLandscapeContent( run.Assets, recipe );
            if ( !landscape )
            {
                err << "WorldGen: " << landscape.GetError() << "\n";
                return 3;
            }
            StressContent content;
            content.Landscape = landscape.ExtractValue();
            if ( stress )
            {
                if ( auto prefab = CheckCityPrefab( run.Assets, recipe.CityPrefab ); !prefab )
                {
                    err << "WorldGen: " << prefab.GetError() << "\n";
                    return 3;
                }
                if ( auto script = CheckScript( run.Assets, recipe.FlyerScript ); !script )
                {
                    err << "WorldGen: " << script.GetError() << "\n";
                    return 3;
                }
                auto probe = LoadMesh( run.Assets, recipe.ProbeMesh, false );
                if ( !probe )
                {
                    err << "WorldGen: " << probe.GetError() << "\n";
                    return 3;
                }
                content.CityPrefab  = recipe.CityPrefab;
                content.FlyerScript = recipe.FlyerScript;
                content.ProbeMesh   = probe.ExtractValue();
            }

            // The tiles' content keys: the scene's directory under the assets root (LandscapeTileBlobPath).
            const fs::path assetsAbs = fs::absolute( run.Assets ).lexically_normal();
            const fs::path outAbs    = fs::absolute( outPath ).lexically_normal();
            const fs::path rel       = outAbs.parent_path().lexically_relative( assetsAbs );
            if ( rel.empty() || *rel.begin() == ".." )
            {
                err << "WorldGen: --out '" << outPath << "' is not under the assets root '" << assetsAbs.generic_string()
                    << "'; a landscape tile is named by an assets: key\n";
                return 2;
            }
            const std::string dir    = rel.generic_string();
            const std::string prefix = std::string( kAssetsScheme ) + ( dir == "." ? std::string() : dir + "/" ) +
                                       outAbs.stem().string() + "_Landscape/";

            // The disk forecast, printed for every stress world and refused against the caller's floor.
            if ( stress )
            {
                const uint64_t projected = Tools::WorldGen::ProjectedStressBytes( recipe );
                out << "WorldGen: projected " << projected / ( 1024 * 1024 ) << " MiB on disk ("
                    << recipe.TilesPerSide * recipe.TilesPerSide << " tiles, the city as instance roots)\n";
                if ( run.MinFreeGb.has_value() )
                {
                    std::error_code error;
                    const auto      space = fs::space( outAbs.parent_path(), error );
                    if ( error )
                    {
                        err << "WorldGen: cannot read the free space of '" << outAbs.parent_path().generic_string()
                            << "': " << error.message() << "\n";
                        return 9;
                    }
                    const uint64_t floor = static_cast<uint64_t>( *run.MinFreeGb ) * kGiB;
                    if ( space.available < projected || space.available - projected < floor )
                    {
                        err << "WorldGen: " << space.available / kGiB << " GiB free less the projected "
                            << projected / kGiB << " GiB leaves less than the --min-free-gb floor of "
                            << *run.MinFreeGb << " GiB; refusing to write\n";
                        return 9;
                    }
                }
            }

            LandscapeWorldSpec ls;
            ls.Name          = run.Name;
            ls.TilesPerSide  = recipe.TilesPerSide;
            ls.QuadsPerTile  = recipe.QuadsPerTile;
            ls.SpacingCm     = recipe.SpacingCm;
            ls.Seed          = run.Seed;
            ls.NoiseHeightCm = recipe.NoiseHeightCm;
            ls.FoliageRect   = recipe.Field;

            const Common::Content::AssetGuid guid =
                 ExistingWorldGuid( outPath ).value_or( Common::Content::AssetGuid::Generate() );

            const auto build = [&]( std::string& json, WorldStats& stats, LandscapeWorld& world ) -> bool
            {
                auto built = stress ? BuildStressWorld( recipe, run.Seed, run.Name, content, prefix, guid, stats )
                                    : BuildLandscapeWorld( ls, content.Landscape, prefix, guid, stats );
                if ( !built )
                {
                    err << "WorldGen: " << built.GetError() << "\n";
                    return false;
                }
                world = built.ExtractValue();
                // --partition on the landscape: one cell per tile by default, as the grid world's tile is one cell.
                if ( !stress && run.Partition )
                    StateWorldPartition( world.Scene, run.PartitionCell.value_or( ls.QuadsPerTile * ls.SpacingCm ),
                                         run.LoadingRange.value_or( kDefaultLoadingRangeCm ) );
                if ( Migration::CanonicaliseSettings( world.Scene.Settings ).Refused )
                {
                    err << "WorldGen: the reflection table was not available, so no Settings block could be "
                           "written.\n";
                    return false;
                }
                // The dependency list the saver states (SCENE-DEPS), so the first editor save changes nothing.
                auto gather = Core::GatherSceneDependencies(
                     world.Scene.Entities, world.Scene.Settings.has_value() ? &*world.Scene.Settings : nullptr,
                     assetsAbs );
                if ( !gather.Refused.empty() )
                {
                    err << "WorldGen: the dependency list does not gather: " << gather.Refused.front() << "\n";
                    return false;
                }
                world.Scene.Header->Dependencies = std::move( gather.Guids );
                json                             = Common::Json::Write( world.Scene );
                return true;
            };

            WorldStats     stats;
            std::string    json;
            LandscapeWorld world;
            const auto     started = std::chrono::steady_clock::now();
            if ( !build( json, stats, world ) )
                return 4;
            const auto elapsedMs =
                 std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - started )
                      .count();
            if ( run.Verify )
            {
                WorldStats     again;
                std::string    second;
                LandscapeWorld other;
                if ( !build( second, again, other ) )
                    return 4;
                bool same = second == json && other.Tiles.size() == world.Tiles.size();
                for ( size_t i = 0; same && i < world.Tiles.size(); ++i )
                    same = other.Tiles[i].Data.Samples() == world.Tiles[i].Data.Samples();
                if ( !same )
                {
                    err << "WorldGen: NOT REPRODUCIBLE - two builds of the landscape differ. Refusing to write.\n";
                    return 5;
                }
                out << "verify: two builds of the same spec are byte-identical (" << json.size() << " bytes, "
                    << world.Tiles.size() << " tiles)\n";
            }

            // Tiles first: the scene names them, so it is written only once every file it names exists.
            for ( const auto& tile : world.Tiles )
                if ( const auto written = World::Landscape::WriteLandscapeTileFile(
                          World::Landscape::LandscapeTileBlobPath( outPath, tile.Id ), tile.Data );
                     !written )
                {
                    err << "WorldGen: " << written.GetError() << "\n";
                    return 6;
                }
            // Through the engine's one scene writer: a partitioned world lands as its header plus one file per
            // entity (v35, WP16).
            if ( const auto written = Core::ExternalEntities::WriteSceneText( outPath, json ); !written )
            {
                err << "WorldGen: " << written.GetError() << "\n";
                return 6;
            }
            out << "WorldGen wrote " << outPath << "\n"
                << "  scene name   : " << run.Name << " (preset '" << run.Chosen->Key << "')\n"
                << "  entities     : " << stats.Entities << " (" << stats.GroundTiles << " landscape tiles"
                << ( stress ? std::format( ", {} city blocks, flyer {}, probe {}", stats.CityBlocks,
                                           Tools::WorldGen::kStressFlyerId, Tools::WorldGen::kStressProbeId )
                            : std::string() )
                << ")\n"
                << "  extent       : " << stats.ExtentCm / 100 << " m square, seed " << run.Seed << "\n"
                << "  bytes        : " << json.size() << "\n"
                << "  generated in : " << elapsedMs << " ms\n";
            return stress || run.Partition ? ReportPartition( outPath, out, err ) : 0;
        }

        bool ParseInt( const std::string& text, int& out )
        {
            try
            {
                size_t     consumed = 0;
                const long value    = std::stol( text, &consumed );
                if ( consumed != text.size() )
                    return false;
                out = static_cast<int>( value );
                return true;
            }
            catch ( ... )
            {
                return false;
            }
        }
    } // namespace

    int RunWorldGen( const std::vector<std::string>& args, std::ostream& out, std::ostream& err )
    {
        std::string        outPath;
        // No project is guessed: not from the working directory and not from the engine directory (the
        // engine is not a project). A run that needs a project — no --assets to read materials from, or a
        // corpus preset, whose meshes are project paths — without --project is refused with the flag to
        // pass; an absent --assets is the assets root the named project's .deproj states (AssetsRoot).
        std::string        assetsRoot;
        std::string        projectRoot;
        std::string        presetKey  = "world";
        std::string        nameOverride;
        std::optional<int> cells;
        std::optional<int> perCell;
        std::optional<int> cellSize;
        std::optional<int> seed;
        std::optional<int> partitionCell;
        std::optional<int> loadingRange;
        std::optional<int> minFreeGb;
        bool               verify    = false;
        bool               partition = false;

        for ( size_t i = 0; i < args.size(); ++i )
        {
            const std::string& a     = args[i];
            const auto         value = [&]( std::string& into ) -> bool
            {
                if ( i + 1 >= args.size() )
                    return false;
                into = args[++i];
                return true;
            };

            std::string v;
            if ( a == "--verify" )
                verify = true;
            else if ( a == "--partition" )
                partition = true;
            else if ( a == "--out" && value( v ) )
                outPath = v;
            else if ( a == "--assets" && value( v ) )
                assetsRoot = v;
            else if ( a == "--project" && value( v ) )
                projectRoot = v;
            else if ( a == "--preset" && value( v ) )
                presetKey = v;
            else if ( a == "--name" && value( v ) )
                nameOverride = v;
            else if ( a == "--cells" && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) )
                {
                    err << "WorldGen: --cells '" << v << "' is not an integer\n";
                    return 2;
                }
                cells = n;
            }
            else if ( a == "--per-cell" && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) )
                {
                    err << "WorldGen: --per-cell '" << v << "' is not an integer\n";
                    return 2;
                }
                perCell = n;
            }
            else if ( a == "--cell-size" && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) )
                {
                    err << "WorldGen: --cell-size '" << v << "' is not an integer\n";
                    return 2;
                }
                cellSize = n;
            }
            else if ( ( a == "--partition-cell" || a == "--loading-range" ) && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) )
                {
                    err << "WorldGen: " << a << " '" << v << "' is not an integer\n";
                    return 2;
                }
                ( a == "--partition-cell" ? partitionCell : loadingRange ) = n;
            }
            else if ( a == "--min-free-gb" && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) || n < 0 )
                {
                    err << "WorldGen: --min-free-gb '" << v << "' is not a non-negative integer\n";
                    return 2;
                }
                minFreeGb = n;
            }
            else if ( a == "--seed" && value( v ) )
            {
                int n = 0;
                if ( !ParseInt( v, n ) )
                {
                    err << "WorldGen: --seed '" << v << "' is not an integer\n";
                    return 2;
                }
                seed = n;
            }
            else
            {
                err << "WorldGen: unrecognised argument '" << a << "'\n" << Usage() << "\n";
                return 2;
            }
        }

        if ( outPath.empty() )
        {
            err << "WorldGen: --out is required\n" << Usage() << "\n";
            return 2;
        }

        // A grid shape with no grid to shape would be a flag that does nothing, and say nothing about it.
        if ( !partition && ( partitionCell.has_value() || loadingRange.has_value() ) )
        {
            err << "WorldGen: --partition-cell and --loading-range shape the WorldPartition block, which only "
                   "--partition writes\n";
            return 2;
        }
        if ( partitionCell.value_or( 1 ) <= 0 || loadingRange.value_or( 1 ) <= 0 )
        {
            err << "WorldGen: --partition-cell and --loading-range must be positive\n";
            return 2;
        }

        const Preset* preset = FindPreset( presetKey );
        if ( preset == nullptr )
        {
            err << "WorldGen: unknown preset '" << presetKey << "'\n" << Usage() << "\n";
            return 2;
        }

        // A recipe preset's size is its recipe file's: the flags that size a grid would be ignored, so they are
        // refused. The stress world is always partitioned, by the recipe's own grid; --min-free-gb guards the
        // forecast only it prints.
        const bool recipeKind = preset->Kind == PresetKind::Landscape || preset->Kind == PresetKind::Stress;
        const bool stressKind = preset->Kind == PresetKind::Stress;
        if ( recipeKind && ( perCell.has_value() || cellSize.has_value() ) )
        {
            err << "WorldGen: preset '" << presetKey
                << "' takes its spacing from the project's recipe file; drop --per-cell and --cell-size\n";
            return 2;
        }
        if ( stressKind && ( cells.has_value() || partition ) )
        {
            err << "WorldGen: preset '" << presetKey
                << "' takes its tiles and its partition grid from the project's recipe file; drop --cells and "
                   "--partition\n";
            return 2;
        }
        if ( minFreeGb.has_value() && !stressKind )
        {
            err << "WorldGen: --min-free-gb guards the stress presets' disk forecast; preset '" << presetKey
                << "' prints none\n";
            return 2;
        }
        if ( cells.value_or( 1 ) <= 0 )
        {
            err << "WorldGen: --cells must be positive\n";
            return 2;
        }

        WorldSpec spec;
        spec.Name       = nameOverride.empty() ? preset->SceneName : nameOverride;
        spec.Cells      = cells.value_or( preset->Cells );
        spec.PerCell    = perCell.value_or( preset->PerCell );
        spec.CellSizeCm    = cellSize.value_or( preset->CellSizeCm );
        spec.DistrictCells = preset->DistrictCells;
        spec.Seed       = static_cast<uint64_t>( seed.value_or( 1 ) );

        if ( !recipeKind && ( spec.Cells <= 0 || spec.PerCell <= 0 || spec.CellSizeCm <= 0 ) )
        {
            err << "WorldGen: --cells, --per-cell and --cell-size must all be positive\n";
            return 2;
        }

        if ( projectRoot.empty() && ( assetsRoot.empty() || preset->Kind == PresetKind::Corpus || recipeKind ) )
        {
            err << "WorldGen: no --project. "
                << ( ( preset->Kind == PresetKind::Corpus )
                          ? std::format(
                                 "Preset '{}' is furnished from "
                                 "the project's corpus list (<project>/WorldCorpus.json; the suite data project "
                                 "Desert/Tests/Data holds one)",
                                 presetKey )
                     : recipeKind ? std::format( "Preset '{}' is made from the project's recipe file (<project>/{})",
                                                 presetKey,
                                                 stressKind ? Tools::WorldGen::kStressRecipeFileName
                                                            : Tools::WorldGen::kLandscapeRecipeFileName )
                                  : std::string( "Without --assets the materials "
                                                 "come from the project" ) )
                << ", and no project is assumed — pass --project <the folder holding the .deproj> "
                   "(the development project is <checkout>/Projects/Desert).\n"
                << Usage() << "\n";
            return 2;
        }
        if ( assetsRoot.empty() )
        {
            // The assets root is the project's own setting (.deproj AssetsRoot), read from the one descriptor
            // in the folder - never a spelled-out folder name.
            std::vector<std::filesystem::path> descriptors;
            std::error_code                    listError;
            for ( const auto& entry : std::filesystem::directory_iterator( projectRoot, listError ) )
                if ( entry.is_regular_file() && entry.path().extension() == ".deproj" )
                    descriptors.push_back( entry.path() );
            if ( listError || descriptors.size() != 1 )
            {
                err << "WorldGen: --project '" << projectRoot << "' must hold exactly one .deproj (found "
                    << descriptors.size()
                    << ( listError ? std::format( ", {}", listError.message() ) : std::string() ) << ").\n";
                return 2;
            }
            const auto json = Common::Utils::FileSystem::ReadFileContent( descriptors.front().string() );
            if ( !json )
            {
                err << "WorldGen: cannot read " << descriptors.front().generic_string() << ": " << json.GetError()
                    << "\n";
                return 2;
            }
            const auto project = Common::Project::ReadProjectFile( json.GetValue() );
            if ( !project )
            {
                err << "WorldGen: " << descriptors.front().generic_string()
                    << " is not a readable project: " << project.GetError() << "\n";
                return 2;
            }
            assetsRoot = ( std::filesystem::path( projectRoot ) / project.GetValue().AssetsRoot ).string();
        }

        if ( recipeKind )
        {
            RecipeRun run;
            run.Chosen        = preset;
            run.Name          = spec.Name;
            run.Seed          = static_cast<uint32_t>( spec.Seed );
            run.Assets        = assetsRoot;
            run.ProjectRoot   = projectRoot;
            run.OutPath       = outPath;
            run.Partition     = partition;
            run.PartitionCell = partitionCell;
            run.LoadingRange  = loadingRange;
            run.Tiles         = cells;
            run.MinFreeGb     = minFreeGb;
            run.Verify        = verify;
            return RunRecipeWorld( run, out, err );
        }

        const std::filesystem::path assets( assetsRoot );
        std::vector<MaterialRef>    palette;
        for ( const char* relative : kBuildingMaterials )
        {
            auto material = LoadMaterial( assets, relative );
            if ( !material.IsSuccess() )
            {
                err << "WorldGen: " << material.GetError() << "\n"
                    << "WorldGen: --assets '" << assetsRoot << "' does not look like the assets root.\n";
                return 3;
            }
            palette.push_back( material.GetValue() );
        }
        auto ground = LoadMaterial( assets, kGroundMaterial );
        if ( !ground.IsSuccess() )
        {
            err << "WorldGen: " << ground.GetError() << "\n";
            return 3;
        }

        std::vector<PropTheme> themes;
        if ( ( preset->Kind == PresetKind::Corpus ) )
        {
            auto loaded = LoadCorpusThemes( projectRoot, assets );
            if ( !loaded )
            {
                err << "WorldGen: " << loaded.GetError() << "\n"
                    << "WorldGen: preset '" << presetKey << "' is furnished from tracked assets only; --project '"
                    << projectRoot << "' / --assets '" << assetsRoot
                    << "' must be the project and assets roots.\n";
                return 3;
            }
            themes = loaded.ExtractValue();
        }

        // Regenerating an existing world keeps that file's identity; a first write mints one. Resolved once,
        // so the --verify rebuild below produces the same bytes.
        const Common::Content::AssetGuid worldGuid =
             ExistingWorldGuid( outPath ).value_or( Common::Content::AssetGuid::Generate() );

        const auto build = [&]( std::string& json, WorldStats& stats ) -> bool
        {
            auto scene = BuildWorld( spec, palette, ground.GetValue(), themes, worldGuid, stats );

            // --partition: the world states a WorldPartition block. By default its level-0 cell IS the
            // generator's tile, so every ground tile is exactly one cell and what the plan promotes is what
            // really crosses a tile edge. --partition-cell makes the grid finer than the tile (the engine's
            // own 128 m default under a 256 m tile puts every ground tile one level up, which is the WP3
            // level ladder under load). The loading range defaults to the 768 m radius the preset's own
            // sizing argument is made against (see kPresets): about 29 of 1024 tiles resident.
            if ( partition )
                StateWorldPartition( scene, partitionCell.value_or( spec.CellSizeCm ),
                                     loadingRange.value_or( kDefaultLoadingRangeCm ) );

            // The Settings block, written the way the ENGINE'S SAVER writes it - every field this build
            // declares, in the registry's order, through the same serializer. Reusing SceneMigrator's
            // canonicaliser rather than hand-writing 51 fields is the difference between a scene that
            // survives its first save unchanged and one that silently gains keys.
            const auto report = Migration::CanonicaliseSettings( scene.Settings );
            if ( report.Refused )
            {
                err << "WorldGen: the reflection table was not available, so no Settings block could be "
                       "written. The scene would load on defaults with nothing said about it.\n";
                return false;
            }

            json = Common::Json::Write( scene );
            return true;
        };

        WorldStats  stats;
        std::string json;
        const auto  started = std::chrono::steady_clock::now();
        if ( !build( json, stats ) )
            return 4;
        const auto elapsedMs =
             std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - started )
                  .count();

        if ( verify )
        {
            // THE CLAIM THE SCENE'S USEFULNESS RESTS ON, CHECKED RATHER THAN ASSERTED. A measuring stick
            // that is a different length each time it is cut measures nothing: every number the programme
            // reports against this file is only comparable with the next if the file is the same file.
            WorldStats  again;
            std::string second;
            if ( !build( second, again ) )
                return 4;
            if ( second != json )
            {
                err << "WorldGen: NOT REPRODUCIBLE - two runs of the same spec produced different bytes ("
                    << json.size() << " vs " << second.size() << "). Refusing to write.\n";
                return 5;
            }
            out << "verify: two builds of the same spec are byte-identical (" << json.size() << " bytes)\n";
        }

        // Through the engine's one scene writer, the editor's save: a --partition world lands as its header plus
        // one file per entity (v35, WP16) - written whole, the editor and the cook would refuse it as the layout
        // before v35 - and any other world lands as the saver's canonical text.
        const auto written = Core::ExternalEntities::WriteSceneText( outPath, json );
        if ( !written )
        {
            err << "WorldGen: " << written.GetError() << "\n";
            return 6;
        }

        // A prop that cannot sit inside its slot crosses its tile, and the partition promotes it - to a level
        // whose loading range spans districts, or to always-loaded where it straddles an axis. Its theme's assets
        // would then be resident everywhere, which is the one thing this instrument must not do (WP14b: three
        // textures kept for the whole flight by two props that crossed x = 0).
        if ( stats.PropsOverhanging > 0 )
        {
            err << "WorldGen: " << stats.PropsOverhanging << " corpus prop(s) are wider than their "
                << spec.CellSizeCm / std::max( 1, static_cast<int>( std::ceil( std::sqrt( spec.PerCell ) ) ) )
                << " cm slot and would cross their tile; lower --per-cell or raise --cell-size\n";
            return 8;
        }

        out << "WorldGen wrote " << outPath << "\n"
            << "  scene name   : " << spec.Name << " (preset '" << presetKey << "')\n"
            << "  entities     : " << stats.Entities << "  (" << stats.Buildings << " buildings, "
            << stats.GroundTiles << " ground tiles, " << stats.Props << " corpus props of which "
            << stats.SkinnedProps << " skinned, 3 fixtures)\n"
            << "  cells        : " << stats.Cells << " of " << spec.CellSizeCm / 100 << " m\n"
            << "  extent       : " << stats.ExtentCm / 100 << " m square\n"
            << "  bytes        : " << json.size() << "\n"
            << "  schema       : SceneVersion " << Core::kSceneVersion << ", UnitVersion " << Core::kUnitVersion
            << "\n"
            << "  generated in : " << elapsedMs << " ms\n";

        return partition ? ReportPartition( outPath, out, err ) : 0;
    }
} // namespace Desert::WorldGen
