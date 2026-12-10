#include <Editor/Import/ImportManager.hpp>
#include <Editor/Import/SourceScene.hpp>

#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Version.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Engine/Assets/MeshDerivedData.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <rflcpp/rfl/json.hpp>

// THE WHOLE IMPORT OF A SOURCE SCENE (the control channel's `import-scene`): read, build, and the report beside
// the scene (<stem>.import.json) - the numbers of the import and the content hash of the source and of every
// texture it names, so an unchanged source whose scene is on disk and was written by this editor build is answered
// from the report without reading.
namespace Desert::Editor
{
    namespace
    {
        namespace fs = std::filesystem;

        struct StoredTexture
        {
            std::string Path;
            std::string Hash;
        };

        struct StoredSceneImport
        {
            std::string                SourceHash;
            std::string                Importer; ///< Common::Version::Full() of the editor that wrote the scene
            std::string                DefaultPawn; ///< SourceSceneBuildOptions the scene was built with
            float                      MinCollidingSizeCm = 0.0f;
            std::vector<StoredTexture> Textures;
            SourceSceneReport          Report;
        };

        // The one spelling of a content hash in the report (StoredSceneImport, StoredTexture).
        std::string HashText( const uint64_t hash )
        {
            return std::to_string( hash );
        }

        Common::ResultStr<std::string> ContentHash( const fs::path& file )
        {
            auto hash = Assets::HashMeshSourceFile( file );
            if ( !hash )
                return Common::MakeError<std::string>( hash.GetError() );
            return Common::MakeSuccess( HashText( hash.GetValue() ) );
        }

        // The stored report of @p reportPath when it states @p sourceHash and every texture it lists still
        // hashes to what it stored, built with @p options; nullopt otherwise (logged when the file is there and does not parse).
        std::optional<SourceSceneReport> StoredReportIfCurrent( const fs::path&    reportPath,
                                                                const std::string& sourceHash,
                                                            const SourceSceneBuildOptions& options )
        {
            const auto read = Common::Utils::FileSystem::ReadFileContentIfExists( reportPath );
            if ( !read || !read.GetValue().has_value() )
                return std::nullopt;
            const auto parsed = rfl::json::read<StoredSceneImport>( *read.GetValue() );
            if ( !parsed )
            {
                LOG_WARN( "[SceneImport] report '{}' does not parse; the source is imported again",
                          reportPath.generic_string() );
                return std::nullopt;
            }
            const StoredSceneImport& stored = parsed.value();
            // A new editor build may carry a new importer (BlendSceneExport.py, SceneBuilder): its scene is built again.
            if ( stored.SourceHash != sourceHash || stored.Importer != Common::Version::Full() ||
                 stored.DefaultPawn != options.DefaultPawn ||
                 stored.MinCollidingSizeCm != options.MinCollidingSizeCm )
                return std::nullopt;
            for ( const StoredTexture& texture : stored.Textures )
            {
                const auto now = ContentHash( texture.Path );
                if ( !now || now.GetValue() != texture.Hash )
                    return std::nullopt;
            }
            return stored.Report;
        }

        void LogImport( const fs::path& source, const SourceSceneReport& report )
        {
            LOG_INFO(
                 "[SceneImport] source={} instances={} objects={} meshes={} materials={} textures={} fields={} "
                 "excluded={} approximated={}",
                 source.generic_string(), report.InstancesWritten, report.ObjectsWritten, report.MeshesWritten,
                 report.MaterialsWritten, report.TexturesWritten, report.FoliageFields, report.Excluded.size(),
                 report.Approximated.size() );
        }
    } // namespace

    Common::ResultStr<SourceSceneReport> ImportSourceScene( const fs::path& source, const std::string& sceneKey,
                                                            const SourceSceneBuildOptions& options )
    {
        using Result              = SourceSceneReport;
        const fs::path file       = source.is_absolute() ? source : Common::Constants::Path::FullPath( source );
        const fs::path scenePath  = Common::Constants::Path::ASSETS_PATH / sceneKey;
        const fs::path reportPath = scenePath.parent_path() / ( scenePath.stem().string() + ".import.json" );

        // The scene file's hash, once: the report keeps it and every mesh of the scene names it.
        const auto sourceHash = Assets::HashMeshSourceFile( file );
        if ( !sourceHash )
            return Common::MakeFormattedError<Result>( "source '{}': {}", file.generic_string(),
                                                       sourceHash.GetError() );
        const SourceSceneOrigin origin{ file, sourceHash.GetValue() };
        const std::string       sourceHashText = HashText( origin.Hash );

        std::error_code ec;
        if ( fs::is_regular_file( scenePath, ec ) )
            if ( auto stored = StoredReportIfCurrent( reportPath, sourceHashText, options ) )
            {
                stored->UpToDate = true;
                LogImport( file, *stored );
                return Common::MakeSuccess( std::move( *stored ) );
            }

        auto scene = ReadSourceScene( file );
        if ( !scene )
            return Common::MakeFormattedError<Result>( "source '{}': {}", file.generic_string(),
                                                       scene.GetError() );

        StoredSceneImport stored;
        stored.SourceHash         = sourceHashText;
        stored.Importer           = Common::Version::Full();
        stored.DefaultPawn        = options.DefaultPawn;
        stored.MinCollidingSizeCm = options.MinCollidingSizeCm;
        for ( const ImportedMaterial& material : scene.GetValue().Materials )
            for ( const auto& [key, entry] : material.Source.Entries )
            {
                if ( !entry.Texture )
                    continue;
                const std::string path = entry.Texture->generic_string();
                if ( std::any_of( stored.Textures.begin(), stored.Textures.end(),
                                  [&]( const StoredTexture& t ) { return t.Path == path; } ) )
                    continue;
                const auto hash = ContentHash( *entry.Texture );
                if ( !hash )
                    return Common::MakeFormattedError<Result>( "material '{}': texture '{}': {}", material.Name,
                                                               path, hash.GetError() );
                stored.Textures.push_back( { path, hash.GetValue() } );
            }
        if ( scene.GetValue().Sky )
        {
            const fs::path& panorama = scene.GetValue().Sky->Panorama;
            const auto      hash     = ContentHash( panorama );
            if ( !hash )
                return Common::MakeFormattedError<Result>( "sky panorama '{}': {}", panorama.generic_string(),
                                                           hash.GetError() );
            stored.Textures.push_back( { panorama.generic_string(), hash.GetValue() } );
        }

        ImportManager manager;
        auto          built = BuildSourceScene( scene.GetValue(), origin, manager, sceneKey, options );
        if ( !built )
            return Common::MakeFormattedError<Result>( "source '{}': {}", file.generic_string(),
                                                       built.GetError() );

        stored.Report = built.GetValue();
        {
            std::ofstream out( reportPath, std::ios::binary | std::ios::trunc );
            out << rfl::json::write( stored );
            out.close();
            if ( !out )
                return Common::MakeFormattedError<Result>( "scene '{}' was written, its report '{}' was not",
                                                           scenePath.generic_string(),
                                                           reportPath.generic_string() );
        }
        LogImport( file, built.GetValue() );
        return built;
    }
} // namespace Desert::Editor
