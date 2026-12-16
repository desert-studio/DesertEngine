#include <Editor/Import/Scene/SourceSceneAssets.hpp>

#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Editor/Core/StaticMeshOutput.hpp>
#include <Editor/Import/CookPaths.hpp>
#include <Editor/Import/ImportedMeshAsset.hpp>
#include <Editor/Import/MaterialAdoption.hpp>
#include <Editor/Import/MaterialImportContract.hpp>
#include <Editor/Import/NodeMeshSplit.hpp>
#include <Editor/Import/TextureImporter.hpp>
#include <Editor/Import/VirtualGeometryGate.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/MaterialFormat.hpp>
#include <Engine/Assets/MeshSourceAsset.hpp>
#include <Engine/Assets/TextureSourceAsset.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <span>
#include <utility>

namespace Desert::Editor
{
    namespace
    {
        namespace fs = std::filesystem;
        using Blend  = std::optional<::Desert::Core::Formats::SurfaceBlendMode>;

        // Copies @p source into @p folder under its own file name, or `<stem>_<n><ext>` when another source
        // already took that name in this import; the copy's path.
        Common::ResultStr<fs::path> CopyInto( const fs::path& source, const fs::path& folder,
                                              const std::vector<std::pair<fs::path, fs::path>>& taken )
        {
            fs::path target = folder / source.filename();
            for ( int n = 1;; ++n )
            {
                const bool used = std::any_of( taken.begin(), taken.end(),
                                               [&]( const auto& copy ) { return copy.second == target; } );
                if ( !used )
                    break;
                target = folder / std::format( "{}_{}{}", source.stem().string(), n, source.extension().string() );
            }
            std::error_code ec;
            fs::create_directories( folder, ec );
            if ( ec )
                return Common::MakeFormattedError<fs::path>( "texture '{}': folder '{}' could not be made: {}",
                                                             source.generic_string(), folder.generic_string(),
                                                             ec.message() );
            fs::copy_file( source, target, fs::copy_options::overwrite_existing, ec );
            if ( ec )
                return Common::MakeFormattedError<fs::path>( "texture '{}' could not be copied to '{}': {}",
                                                             source.generic_string(), target.generic_string(),
                                                             ec.message() );
            return Common::MakeSuccess( target );
        }

        // The blend of the .demat at @p path through its shader (ImportManager::PublishedShaderBlend); nullopt
        // when the file, its shader or the shader's published blend is not there.
        Blend MaterialBlend( const fs::path& path )
        {
            const auto read = Common::Utils::FileSystem::ReadFileContentIfExists( path );
            if ( !read || !read.GetValue().has_value() )
                return std::nullopt;
            const auto material = Assets::ParseMaterialJson( path.generic_string(), *read.GetValue() );
            if ( !material )
                return std::nullopt;
            const Common::Content::AssetGuid shader = material.GetValue().ShaderGuid();
            if ( shader.IsNull() )
                return std::nullopt;
            return ImportManager::PublishedShaderBlend( shader );
        }

        using Intent = ::Desert::Core::Formats::TextureIntent;

        // The slot that binds a texture asset, and what that slot says the image is.
        struct SlotIntent
        {
            Intent      Of = Intent::Unspecified;
            std::string Material;
            std::string Slot;
        };

        // The intent of every texture the scene's .demat files bind, keyed by the texture asset's stable key: the
        // `Intent(...)` its slot declares in the material's shader (ImportTemplate::TextureIntents). A slot that
        // declares none gives no row. One texture in two slots of different intent is refused, naming both.
        Common::ResultStr<std::map<std::string, SlotIntent>>
        SlotIntents( const std::vector<ImportedMaterial>& materials, const fs::path& anchor )
        {
            using Result = std::map<std::string, SlotIntent>;
            std::map<std::string, ImportTemplate> templates; // by the shader's stable key
            Result                                out;
            for ( const ImportedMaterial& material : materials )
            {
                const fs::path path = MaterialAdoption::MaterialAssetPath( anchor, material.Name );
                const auto     read = Common::Utils::FileSystem::ReadFileContentIfExists( path );
                if ( !read )
                    return Common::MakeError<Result>( read.GetError() );
                if ( !read.GetValue().has_value() )
                    return Common::MakeFormattedError<Result>( "material '{}': '{}' was not written", material.Name,
                                                               path.generic_string() );
                const auto data = Assets::ParseMaterialJson( path.generic_string(), *read.GetValue() );
                if ( !data )
                    return Common::MakeError<Result>( data.GetError() );
                // A material with no shader draws the engine default, whose slots say nothing of its images.
                if ( !data.GetValue().Shader )
                    continue;
                const std::string& shaderKey = data.GetValue().Shader->Path;
                auto               known     = templates.find( shaderKey );
                if ( known == templates.end() )
                {
                    const fs::path shaderPath = Common::AssetHandle::PathForStableKey( shaderKey );
                    const auto     text       = Common::Utils::FileSystem::ReadFileContentIfExists( shaderPath );
                    if ( !text || !text.GetValue().has_value() )
                        return Common::MakeFormattedError<Result>( "material '{}': its shader '{}' cannot be read",
                                                                   material.Name, shaderPath.generic_string() );
                    auto shader = ReadImportTemplate( *text.GetValue(), shaderKey );
                    if ( !shader )
                        return Common::MakeFormattedError<Result>( "material '{}': {}", material.Name,
                                                                   shader.GetError() );
                    known = templates.emplace( shaderKey, shader.ExtractValue() ).first;
                }
                for ( const Assets::MaterialAssetRef& ref : data.GetValue().Textures )
                {
                    const auto declared = known->second.TextureIntents.find( ref.Name );
                    if ( declared == known->second.TextureIntents.end() )
                        continue;
                    const auto [row, added] =
                         out.try_emplace( ref.Path, SlotIntent{ declared->second, material.Name, ref.Name } );
                    if ( !added && row->second.Of != declared->second )
                        return Common::MakeFormattedError<Result>(
                             "texture '{}' is slot '{}' of material '{}' and slot '{}' of material '{}', whose "
                             "intents differ",
                             ref.Path, row->second.Slot, row->second.Material, ref.Name, material.Name );
                }
            }
            return Common::MakeSuccess( std::move( out ) );
        }

        // The texture asset at @p asset takes @p intent when it states none (an asset made before its slot bound
        // it), with the colour space that intent implies for @p source; an intent it states is the author's and
        // stays. True when the file changed.
        Common::ResultStr<bool> AdoptSlotIntent( const fs::path& asset, const fs::path& source, const Intent intent )
        {
            auto read = Assets::ReadTextureSourceAssetFile( asset );
            if ( !read )
                return Common::MakeError<bool>( read.GetError() );
            Assets::TextureSourceAsset texture = read.ExtractValue();
            if ( texture.Import.Settings.Intent != Intent::Unspecified || intent == Intent::Unspecified )
                return Common::MakeSuccess( false );
            const auto bytes = Common::Utils::FileSystem::ReadByteFileContent( source );
            if ( !bytes )
                return Common::MakeError<bool>( bytes.GetError() );
            texture.Import.Settings.Intent = intent;
            texture.Import.Settings.ColorSpace =
                 Assets::DefaultTextureColorSpace( intent, std::as_bytes( std::span( bytes.GetValue() ) ) );
            if ( const auto written = Assets::WriteTextureSourceAssetFile( asset, texture ); !written )
                return Common::MakeError<bool>( written.GetError() );
            return Common::MakeSuccess( true );
        }
    } // namespace

    fs::path SourceSceneAnchor( const std::string& sceneName )
    {
        return Common::Constants::Path::MESH_PATH / ( sceneName + ".scene" );
    }

    Common::ResultStr<Assets::AssetHandle> NotedHandleOf( const fs::path& file )
    {
        Assets::ContentRegistry::NoteFile( file );
        return LoadedHandleOf( file );
    }

    Common::ResultStr<SourceSceneAssets>
    WriteSourceSceneAssets( const SourceScene& scene, const SourceSceneOrigin& origin, ImportManager& manager,
                            const std::vector<fs::path>& replaceable )
    {
        using Result             = SourceSceneAssets;
        const fs::path    anchor = SourceSceneAnchor( scene.Name );
        SourceSceneAssets out;

        // TEXTURES: every image a material names, copied once under Textures/<Name>/; the materials then name
        // the copies, so each .detex is written beside its image inside the project.
        std::vector<ImportedMaterial>              materials = scene.Materials;
        std::vector<std::pair<fs::path, fs::path>> copies;
        const fs::path textureFolder = Common::Constants::Path::TEXTUREDIR_PATH / scene.Name;
        for ( ImportedMaterial& material : materials )
            for ( auto& [key, entry] : material.Source.Entries )
            {
                if ( !entry.Texture )
                    continue;
                const fs::path source = *entry.Texture;
                const auto     known  = std::find_if( copies.begin(), copies.end(),
                                                      [&]( const auto& copy ) { return copy.first == source; } );
                if ( known != copies.end() )
                {
                    entry.Texture = known->second;
                    continue;
                }
                auto copy = CopyInto( source, textureFolder, copies );
                if ( !copy )
                    return Common::MakeFormattedError<Result>( "material '{}': {}", material.Name,
                                                               copy.GetError() );
                entry.Texture = copy.GetValue();
                copies.emplace_back( source, copy.ExtractValue() );
            }

        // MATERIALS: a .demat already under Materials/<Name>/ keeps its GUID (MaterialAdoption), and the meshes
        // are pointed at that GUID below; a missing one, or one in @p replaceable (the importer's own, unedited),
        // is written through the template it chooses. Any other existing one is the artist's and is kept.
        std::vector<std::pair<Common::Content::AssetGuid, Common::Content::AssetGuid>> adopted;
        for ( ImportedMaterial& material : materials )
        {
            const auto existing = MaterialAdoption::ReadExistingMaterialGuid(
                 MaterialAdoption::MaterialAssetPath( anchor, material.Name ) );
            if ( !existing )
                return Common::MakeError<Result>( existing.GetError() );
            if ( existing.GetValue().has_value() && *existing.GetValue() != material.Guid )
            {
                adopted.emplace_back( material.Guid, *existing.GetValue() );
                material.Guid = *existing.GetValue();
            }
            const fs::path path    = MaterialAdoption::MaterialAssetPath( anchor, material.Name );
            const auto     replace = std::ranges::find( replaceable, path ) != replaceable.end()
                                          ? ExistingMaterial::Replace
                                          : ExistingMaterial::Keep;
            if ( auto written = manager.SerializeMaterialAsset( material, anchor, ImportPass::Import, replace );
                 !written )
                return Common::MakeFormattedError<Result>( "material '{}': {}", material.Name,
                                                           written.GetError() );
        }
        out.Materials = materials.size();

        // Every copied image is an imported texture with the intent of the slot that binds it (a kept .demat
        // imported nothing this time; an asset made before its slot bound it takes the slot's intent now).
        const auto intents = SlotIntents( materials, anchor );
        if ( !intents )
            return Common::MakeError<Result>( intents.GetError() );
        for ( const auto& [source, copy] : copies )
        {
            const fs::path asset  = TextureImporter::AssetPathFor( copy );
            const auto     slot   = intents.GetValue().find( Common::AssetHandle::StableKeyForPath( asset ) );
            const Intent   intent = slot != intents.GetValue().end() ? slot->second.Of : Intent::Unspecified;
            if ( const auto made = TextureImporter::ImportSourceAsset( copy, intent ); !made )
                return Common::MakeFormattedError<Result>( "texture '{}' (from '{}'): {}", copy.generic_string(),
                                                           source.generic_string(), made.GetError() );
            if ( const auto adopted = AdoptSlotIntent( asset, copy, intent ); !adopted )
                return Common::MakeFormattedError<Result>( "texture '{}': {}", asset.generic_string(),
                                                           adopted.GetError() );
            if ( static_cast<uint64_t>( manager.ImportTexture( copy ) ) == 0 )
                return Common::MakeFormattedError<Result>( "texture '{}' (from '{}') did not import",
                                                           copy.generic_string(), source.generic_string() );
        }
        out.Textures = copies.size();

        std::vector<Assets::MeshMaterialSlot> named;
        named.reserve( materials.size() );
        for ( const ImportedMaterial& material : materials )
            named.push_back( { material.Name, material.Guid } );

        // MESHES: one .stmesh per unique mesh under Meshes/<Name>/, Virtual Geometry asked for and judged.
        const fs::path  meshFolder = Common::Constants::Path::MESH_PATH / scene.Name;
        std::error_code ec;
        fs::create_directories( meshFolder, ec );
        if ( ec )
            return Common::MakeFormattedError<Result>( "mesh folder '{}' could not be made: {}",
                                                       meshFolder.generic_string(), ec.message() );
        Assets::MeshImportSettings asked;
        asked.UpAxis          = Assets::MeshSourceUpAxis::Y; // the reader hands centimetres, Y up
        asked.VirtualGeometry = true;
        out.Meshes.reserve( scene.Meshes.size() );
        for ( const SourceSceneMesh& sourceMesh : scene.Meshes )
        {
            Assets::Serialization::MeshAssetData mesh = sourceMesh.Mesh;
            for ( auto& submesh : mesh.Submeshes )
                for ( const auto& [derived, kept] : adopted )
                    if ( submesh.MaterialGuid == derived )
                        submesh.MaterialGuid = kept;

            const fs::path path      = meshFolder / std::format( "{}{}", StaticMeshAssetName( sourceMesh.Name ),
                                                                 Common::Constants::Extensions::STATIC_MESH );
            auto           converted = MeshSourceFromImport( mesh, named, path.generic_string() );
            if ( !converted )
                return Common::MakeFormattedError<Result>( "mesh '{}': {}", sourceMesh.Name,
                                                           converted.GetError() );
            if ( const std::string warning = SkippedFacesWarning( converted.GetValue(), path.generic_string() );
                 !warning.empty() )
                LOG_WARN( "{}", warning );

            // Imported from the scene file: every mesh names it and its hash (as NodeMeshSplit names the one
            // source its node meshes came from); the scene is re-imported as a whole, never one mesh of it.
            Assets::MeshSourceAsset asset;
            asset.Kind              = Common::Content::ContentKind::StaticMesh;
            asset.Guid              = NodeMeshGuid( anchor, sourceMesh.Name );
            asset.Name              = path.stem().string();
            asset.Import.SourceFile = Common::AssetHandle::StableKeyForPath( origin.File );
            asset.Import.SourceHash = origin.Hash;
            asset.Import.Settings   = GateVirtualGeometry( asked, mesh, named, anchor, path.generic_string() );
            asset.Source            = std::move( converted.ExtractValue().Source );
            if ( auto written = Assets::WriteMeshSourceAssetFile( path, asset ); !written )
                return Common::MakeFormattedError<Result>( "mesh '{}' could not be written to '{}': {}",
                                                           sourceMesh.Name, path.generic_string(),
                                                           written.GetError() );
            auto handle = NotedHandleOf( path );
            if ( !handle )
                return Common::MakeFormattedError<Result>( "mesh '{}': {}", sourceMesh.Name, handle.GetError() );

            SourceSceneMeshAsset written{ path, handle.GetValue(), asset.Guid, {} };
            for ( const auto& submesh : mesh.Submeshes )
            {
                const auto material =
                     std::find_if( materials.begin(), materials.end(),
                                   [&]( const ImportedMaterial& m ) { return m.Guid == submesh.MaterialGuid; } );
                written.Blends.push_back(
                     material == materials.end()
                          ? Blend{}
                          : MaterialBlend( MaterialAdoption::MaterialAssetPath( anchor, material->Name ) ) );
            }
            out.Meshes.push_back( std::move( written ) );
        }
        return Common::MakeSuccess( std::move( out ) );
    }

    Common::ResultStr<Assets::AssetHandle>
    WriteSourceSceneSkybox( const SourceSceneSky& sky, const std::string& sceneName, ImportManager& manager )
    {
        using Result = Assets::AssetHandle;
        auto copy    = CopyInto( sky.Panorama, Common::Constants::Path::SKYBOX_PATH / sceneName, {} );
        if ( !copy )
            return Common::MakeFormattedError<Result>( "sky panorama: {}", copy.GetError() );
        // Under the skybox root the texture import writes a Skybox asset (TextureImporter::ImportSourceAsset).
        if ( static_cast<uint64_t>( manager.ImportTexture( copy.GetValue() ) ) == 0 )
            return Common::MakeFormattedError<Result>( "sky panorama '{}' did not import",
                                                       copy.GetValue().generic_string() );
        auto handle = NotedHandleOf( TextureImporter::AssetPathFor( copy.GetValue() ) );
        if ( !handle )
            return Common::MakeFormattedError<Result>( "sky panorama: {}", handle.GetError() );
        return handle;
    }
} // namespace Desert::Editor
