#include <Editor/Import/Scene/SourceSceneAssets.hpp>

#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Editor/Core/StaticMeshOutput.hpp>
#include <Editor/Import/CookPaths.hpp>
#include <Editor/Import/ImportedMeshAsset.hpp>
#include <Editor/Import/MaterialAdoption.hpp>
#include <Editor/Import/NodeMeshSplit.hpp>
#include <Editor/Import/TextureImporter.hpp>
#include <Editor/Import/VirtualGeometryGate.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/MaterialFormat.hpp>
#include <Engine/Assets/MeshSourceAsset.hpp>

#include <algorithm>
#include <format>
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
    WriteSourceSceneAssets( const SourceScene& scene, const SourceSceneOrigin& origin, ImportManager& manager )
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

        // MATERIALS: a .demat already under Materials/<Name>/ is kept with its GUID (MaterialAdoption), and the
        // meshes are pointed at that GUID below; a missing one is written through the template it chooses.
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
            if ( auto written = manager.SerializeMaterialAsset( material, anchor, ImportPass::Import ); !written )
                return Common::MakeFormattedError<Result>( "material '{}': {}", material.Name,
                                                           written.GetError() );
        }
        out.Materials = materials.size();

        // Every copied image is an imported texture (a kept .demat imported nothing this time).
        for ( const auto& [source, copy] : copies )
            if ( static_cast<uint64_t>( manager.ImportTexture( copy ) ) == 0 )
                return Common::MakeFormattedError<Result>( "texture '{}' (from '{}') did not import",
                                                           copy.generic_string(), source.generic_string() );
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
