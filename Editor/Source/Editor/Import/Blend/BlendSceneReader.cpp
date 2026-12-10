#include <Editor/Import/SourceScene.hpp>

#include <Editor/Import/Blend/BlenderProcess.hpp>
#include <Editor/Import/TextureSourceFormats.hpp>
#include <Editor/Platform/ChildProcess.hpp>

#include <Common/Content/AssetGuid.hpp>
#include <Common/Content/DerivedDataCache.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Json/ReadWrite.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Common/Utilities/PakFile.hpp>

#include <Engine/Core/Formats/SamplerState.hpp>
#include <Engine/Geometry/MikkTangents.hpp>

#include <cmath>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

// THE BLENDER HALF OF THE SCENE IMPORT (SourceScene.hpp). Blender itself reads the file: BlendSceneExport.py runs
// in headless Blender (BlenderProcess.hpp) and writes the scene, already in engine units and axes, into one entry
// of the DDC bucket "SourceScene"; this file keys that entry, runs the script on a miss and turns the entry into a
// SourceScene. The entry is keyed by the .blend's bytes and the script's text with the extension list it was
// given; the images and libraries the .blend points at are hashed into the entry's sources.json and re-checked on
// every read, so an edited texture re-runs the export as an edited .blend does.
namespace Desert::Editor
{
    namespace
    {
        // The manifest BlendSceneExport.py writes; FORMAT_VERSION there.
        constexpr int kManifestVersion = 2;

        // Version: bump when the entry's layout or meaning changes for the same .blend and script.
        constexpr Common::DDC::Deriver kSourceSceneDeriver{ "SourceScene", "", { 0x534F5552'43455343ull, 1 } };

        // One vertex as the script writes it: position 3, normal 3, uv 2 (float32), one triangle as uint32 x 3.
        constexpr size_t kVertexBytes   = 8 * sizeof( float );
        constexpr size_t kTriangleBytes = 3 * sizeof( uint32_t );
        constexpr size_t kMatrixBytes   = 16 * sizeof( float );

        struct ManifestSampler
        {
            std::string WrapU;
            std::string WrapV;
            std::string Filter;
        };

        struct ManifestEntry
        {
            std::string                       Key;
            std::optional<std::vector<float>> Value;
            std::optional<std::string>        Texture;
            std::optional<ManifestSampler>    Sampler;
        };

        struct ManifestMaterial
        {
            std::string                Name;
            std::vector<ManifestEntry> Entries;
        };

        struct ManifestSubmesh
        {
            uint32_t Material      = 0;
            uint64_t VertexCount   = 0;
            uint64_t TriangleCount = 0;
        };

        struct ManifestMesh
        {
            std::string                  Name;
            std::string                  File;
            bool                         HasUV          = false;
            bool                         CastShadows    = true;
            uint64_t                     PlacementCount = 0;
            std::vector<ManifestSubmesh> Submeshes;
        };

        struct ManifestSun
        {
            std::string        Name;
            std::vector<float> Direction;
            std::vector<float> Color;
            float              IlluminanceLux         = 0.0f;
            float              AngularDiameterDegrees = 0.0f;
        };

        struct ManifestSky
        {
            std::string          Panorama;
            float                RotationDegrees = 0.0f;
            float                Intensity       = 1.0f;
            std::optional<float> LightingScale; ///< required: absent is refused by name
        };

        // The source's display transform and exposure; every field required, an absent one refused by name.
        struct ManifestView
        {
            std::optional<std::string> Transform;
            std::optional<float>       ExposureEV;
            std::optional<float>       FilmExposure;
            std::optional<float>       LumensPerWatt; ///< the script's photometric constant, its one home
        };

        struct ManifestCamera
        {
            std::string        Name;
            std::vector<float> Position;
            std::vector<float> Forward;
            std::vector<float> Up;
            float              VerticalFovDegrees = 0.0f;
            float              NearCm             = 0.0f;
            float              FarCm              = 0.0f;
        };

        struct ManifestNote
        {
            std::string Subject;
            std::string Reason;
        };

        struct ManifestCensus
        {
            uint64_t Instances    = 0;
            uint64_t Objects      = 0;
            uint64_t UniqueMeshes = 0;
            uint64_t Triangles    = 0;
        };

        struct Manifest
        {
            int                           Version = 0;
            int                           Frame   = 0;
            std::string                   ViewLayer;
            ManifestCensus                Census;
            std::vector<ManifestMesh>     Meshes;
            std::vector<ManifestMaterial> Materials;
            std::vector<std::string>      Sources;
            std::vector<ManifestSun>      Suns;
            std::optional<ManifestSky>    Sky;
            std::optional<ManifestView>   View;
            std::vector<ManifestCamera>   Cameras;
            std::vector<float>            PlayerStart;
            float                         PlayerStartYawDegrees = 0.0f;
            std::vector<ManifestNote>     Excluded;
            std::vector<ManifestNote>     Approximated;
        };

        // sources.json: the hash of every file besides the .blend the entry was made from.
        struct SourceFile
        {
            std::string Path;
            uint64_t    Hash = 0;
        };

        struct SourceFiles
        {
            std::vector<SourceFile> Files;
        };

        constexpr const char* kKnownKeys[] = {
             BlenderMaterialKey::kBaseColor,        BlenderMaterialKey::kMetallic,
             BlenderMaterialKey::kRoughness,        BlenderMaterialKey::kNormal,
             BlenderMaterialKey::kNormalStrength,   BlenderMaterialKey::kEmission,
             BlenderMaterialKey::kEmissionStrength, BlenderMaterialKey::kAlphaCutoff,
             BlenderMaterialKey::kAlphaMask,        BlenderMaterialKey::kHeight,
             BlenderMaterialKey::kHeightScaleCm,    BlenderMaterialKey::kHeightCenter,
             BlenderMaterialKey::kSubsurfaceColor,  BlenderMaterialKey::kUVScale,
             BlenderMaterialKey::kUVOffset,         BlenderMaterialKey::kDoubleSided,
             SourceMaterialKey::kAlphaMask,         SourceMaterialKey::kFoliage,
             SourceMaterialKey::kTwoSided,          SourceMaterialKey::kLayered,
             BlenderMaterialKey::kLayerBaseColor,   BlenderMaterialKey::kLayerMetallic,
             BlenderMaterialKey::kLayerRoughness,   BlenderMaterialKey::kLayerNormal,
             BlenderMaterialKey::kLayerNormalStrength, BlenderMaterialKey::kLayerUVScale,
             BlenderMaterialKey::kLayerUVOffset,    BlenderMaterialKey::kLayerMask,
        };

        bool IsKnownKey( std::string_view key )
        {
            for ( const char* known : kKnownKeys )
                if ( key == known )
                    return true;
            return false;
        }

        std::optional<glm::vec3> Vec3( const std::vector<float>& v )
        {
            if ( v.size() != 3 )
                return std::nullopt;
            return glm::vec3( v[0], v[1], v[2] );
        }

        Common::ResultStr<uint64_t> HashFile( const std::filesystem::path& file )
        {
            const auto bytes = Common::Utils::FileSystem::ReadByteFileContent( file );
            if ( !bytes )
                return Common::MakeError<uint64_t>( bytes.GetError() );
            return Common::MakeSuccess(
                 Common::Utils::PakContentHash( bytes.GetValue().data(), bytes.GetValue().size() ) );
        }

        // Whether the entry is whole and every file it was made from still hashes as it did.
        bool IsCurrent( const std::filesystem::path& entry )
        {
            std::error_code ec;
            if ( !std::filesystem::is_regular_file( entry / "manifest.json", ec ) )
                return false;
            const auto sources = Common::Json::ReadFile<SourceFiles>( entry / "sources.json" );
            if ( !sources )
                return false;
            for ( const SourceFile& file : sources.GetValue().Files )
            {
                const auto hash = HashFile( Platform::PathFromUtf8( file.Path ) );
                if ( !hash || hash.GetValue() != file.Hash )
                {
                    LOG_INFO( "[SourceScene] {} changed since {} was exported", file.Path, entry.string() );
                    return false;
                }
            }
            return true;
        }

        // Runs the script into a staging folder, hashes its sources, then moves the folder to `entry`.
        Common::BoolResultStr Export( const std::filesystem::path& source, const std::filesystem::path& script,
                                      const std::vector<std::string>& extensions,
                                      const std::filesystem::path&    entry )
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const fs::path  staging = fs::path( entry ).concat( ".staging" );
            fs::remove_all( staging, ec );
            if ( !fs::create_directories( staging, ec ) )
                return Common::MakeFormattedError( "cannot create {}: {}", staging.string(), ec.message() );

            std::vector<std::string> arguments = { Platform::Utf8Argument( staging ) };
            arguments.insert( arguments.end(), extensions.begin(), extensions.end() );
            const auto exported = RunBlenderScript( source, script, arguments, staging / "blender.log" );
            if ( !exported )
            {
                const auto refusal = Common::Utils::FileSystem::ReadFileContentIfExists( staging / "refusal.txt" );
                if ( refusal && refusal.GetValue() )
                    return Common::MakeFormattedError( "'{}' refused: {}", source.string(), *refusal.GetValue() );
                return Common::MakeError( exported.GetError() );
            }

            const auto manifest = Common::Json::ReadFile<Manifest>( staging / "manifest.json" );
            if ( !manifest )
                return Common::MakeError( manifest.GetError() );
            SourceFiles sources;
            for ( const std::string& file : manifest.GetValue().Sources )
            {
                const auto hash = HashFile( Platform::PathFromUtf8( file ) );
                if ( !hash )
                    return Common::MakeError( hash.GetError() );
                sources.Files.push_back( { file, hash.GetValue() } );
            }
            if ( const auto written = Common::Json::WriteFileAtomic( staging / "sources.json", sources );
                 !written )
                return Common::MakeError( written.GetError() );

            fs::remove_all( entry, ec );
            fs::rename( staging, entry, ec );
            if ( ec )
                return Common::MakeFormattedError( "cannot move {} to {}: {}", staging.string(), entry.string(),
                                                   ec.message() );
            return Common::MakeSuccess( true );
        }

        std::filesystem::path InEntry( const std::filesystem::path& entry, const std::string& path )
        {
            const std::filesystem::path p = Platform::PathFromUtf8( path );
            return p.is_absolute() ? p : entry / p;
        }

        Common::ResultStr<std::vector<ImportedMaterial>> ReadMaterials( const Manifest&              manifest,
                                                                        const std::filesystem::path& entry )
        {
            using Result = std::vector<ImportedMaterial>;
            std::vector<ImportedMaterial> materials;
            for ( const ManifestMaterial& row : manifest.Materials )
            {
                ImportedMaterial material{ row.Name, SourceMaterial{ row.Name, {} },
                                           Common::Content::AssetGuid::Generate() };
                for ( const ManifestEntry& e : row.Entries )
                {
                    if ( !IsKnownKey( e.Key ) )
                        return Common::MakeFormattedError<Result>( "material '{}': unknown key '{}'", row.Name,
                                                                   e.Key );
                    SourceMaterialEntry entryValue;
                    if ( e.Value )
                    {
                        if ( e.Value->size() != 4 )
                            return Common::MakeFormattedError<Result>(
                                 "material '{}': key '{}' holds {} values, not 4", row.Name, e.Key,
                                 e.Value->size() );
                        entryValue.Value =
                             glm::vec4( ( *e.Value )[0], ( *e.Value )[1], ( *e.Value )[2], ( *e.Value )[3] );
                    }
                    if ( e.Texture )
                        entryValue.Texture = InEntry( entry, *e.Texture );
                    if ( e.Sampler )
                    {
                        const auto wrapU  = Core::Formats::ParseSamplerWrap( e.Sampler->WrapU );
                        const auto wrapV  = Core::Formats::ParseSamplerWrap( e.Sampler->WrapV );
                        const auto filter = Core::Formats::ParseSamplerFilter( e.Sampler->Filter );
                        if ( !wrapU || !wrapV || !filter )
                            return Common::MakeFormattedError<Result>(
                                 "material '{}': key '{}' has sampler {}/{}/{}", row.Name, e.Key, e.Sampler->WrapU,
                                 e.Sampler->WrapV, e.Sampler->Filter );
                        entryValue.Sampler = Core::Formats::SamplerState{ *wrapU, *wrapV, *filter };
                    }
                    material.Source.Entries.emplace( e.Key, std::move( entryValue ) );
                }
                materials.push_back( std::move( material ) );
            }
            return Common::MakeSuccess( std::move( materials ) );
        }

        Common::ResultStr<Assets::Serialization::MeshAssetData>
        ReadMesh( const ManifestMesh& row, const std::filesystem::path& entry,
                  const std::vector<ImportedMaterial>& materials, uint64_t& triangles )
        {
            using Result     = Assets::Serialization::MeshAssetData;
            const auto bytes = Common::Utils::FileSystem::ReadByteFileContent( entry / row.File );
            if ( !bytes )
                return Common::MakeError<Result>( bytes.GetError() );
            const std::vector<uint8_t>& data = bytes.GetValue();

            size_t expected = 0;
            for ( const ManifestSubmesh& s : row.Submeshes )
                expected += s.VertexCount * kVertexBytes + s.TriangleCount * kTriangleBytes;
            if ( data.size() != expected )
                return Common::MakeFormattedError<Result>( "mesh '{}': {} holds {} bytes, the manifest says {}",
                                                           row.Name, row.File, data.size(), expected );

            Result mesh;
            size_t vertexAt = 0;
            size_t indexAt  = 0;
            for ( const ManifestSubmesh& s : row.Submeshes )
                indexAt += s.VertexCount * kVertexBytes;

            for ( size_t i = 0; i < row.Submeshes.size(); ++i )
            {
                const ManifestSubmesh& s = row.Submeshes[i];
                if ( s.Material >= materials.size() )
                    return Common::MakeFormattedError<Result>( "mesh '{}': submesh {} names material {} of {}",
                                                               row.Name, i, s.Material, materials.size() );

                Assets::Serialization::SubmeshData submesh{};
                submesh.Name         = row.Name + "_" + std::to_string( i );
                submesh.VertexOffset = static_cast<uint32_t>( mesh.StaticVertices.size() );
                submesh.IndexOffset  = static_cast<uint32_t>( mesh.Indices.size() * 3 );
                submesh.IndexCount   = static_cast<uint32_t>( s.TriangleCount * 3 );
                submesh.Transform    = glm::mat4( 1.0f );
                submesh.MaterialGuid = materials[s.Material].Guid;

                glm::vec3 low( std::numeric_limits<float>::max() );
                glm::vec3 high( std::numeric_limits<float>::lowest() );
                for ( uint64_t v = 0; v < s.VertexCount; ++v, vertexAt += kVertexBytes )
                {
                    float f[8];
                    std::memcpy( f, data.data() + vertexAt, kVertexBytes );
                    Assets::Serialization::StaticVertexData vertex{};
                    vertex.Position = glm::vec3( f[0], f[1], f[2] );
                    vertex.Normal   = glm::vec3( f[3], f[4], f[5] );
                    vertex.TexCoord = glm::vec2( f[6], f[7] );
                    low             = glm::min( low, vertex.Position );
                    high            = glm::max( high, vertex.Position );
                    mesh.StaticVertices.push_back( vertex );
                }
                submesh.BoundingBox = Common::Math::AABB{ low, high };

                for ( uint64_t t = 0; t < s.TriangleCount; ++t, indexAt += kTriangleBytes )
                {
                    Assets::Serialization::IndexData triangle{};
                    std::memcpy( &triangle, data.data() + indexAt, kTriangleBytes );
                    if ( triangle.V1 >= s.VertexCount || triangle.V2 >= s.VertexCount ||
                         triangle.V3 >= s.VertexCount )
                        return Common::MakeFormattedError<Result>(
                             "mesh '{}': submesh {} triangle {} points past its "
                             "{} vertices",
                             row.Name, i, t, s.VertexCount );
                    mesh.Indices.push_back( triangle );
                }
                triangles += s.TriangleCount;

                // Without a UV map there is no tangent space; the frame stays zero (AssimpImporter's rule).
                if ( row.HasUV && s.TriangleCount > 0 )
                {
                    const auto range = std::span( mesh.Indices ).subspan( mesh.Indices.size() - s.TriangleCount );
                    const auto split =
                         Geometry::ApplyMikkTangents( mesh.StaticVertices, submesh.VertexOffset, range );
                    if ( !split )
                        return Common::MakeFormattedError<Result>(
                             "mesh '{}': MikkTSpace could not allocate its working set ({} triangles)", row.Name,
                             s.TriangleCount );
                    submesh.VertexCount = static_cast<uint32_t>( split->size() );
                }
                else
                    submesh.VertexCount = static_cast<uint32_t>( s.VertexCount );
                mesh.Submeshes.push_back( std::move( submesh ) );
            }
            return Common::MakeSuccess( std::move( mesh ) );
        }

        // The source's view as the engine's: AgX and Filmic have an operator of their own; any other transform is
        // drawn with Filmic and noted. The luminance mapped to 1.0 is LumensPerWatt * 2^-ExposureEV / FilmExposure
        // (Blender scales scene radiance by 2^Exposure, Cycles film by Film Exposure, before the transform).
        Common::ResultStr<SourceSceneView> ReadView( const std::optional<ManifestView>& row, const std::string& subject,
                                                     std::vector<SourceSceneNote>& approximated )
        {
            using Result = SourceSceneView;
            if ( !row )
                return Common::MakeError<Result>( "the manifest has no View" );
            if ( !row->Transform )
                return Common::MakeError<Result>( "the manifest's View has no Transform" );
            if ( !row->ExposureEV )
                return Common::MakeError<Result>( "the manifest's View has no ExposureEV" );
            if ( !row->FilmExposure )
                return Common::MakeError<Result>( "the manifest's View has no FilmExposure" );
            if ( !row->LumensPerWatt )
                return Common::MakeError<Result>( "the manifest's View has no LumensPerWatt" );
            if ( !( *row->FilmExposure > 0.0f ) || !( *row->LumensPerWatt > 0.0f ) )
                return Common::MakeFormattedError<Result>(
                     "the manifest's View has FilmExposure {} and LumensPerWatt {}; both must be positive",
                     *row->FilmExposure, *row->LumensPerWatt );
            SourceSceneView view;
            if ( *row->Transform == "AgX" )
                view.Tonemapper = ::Desert::Core::TonemapOperator::AgX;
            else if ( *row->Transform == "Filmic" )
                view.Tonemapper = ::Desert::Core::TonemapOperator::Filmic;
            else
            {
                view.Tonemapper = ::Desert::Core::TonemapOperator::Filmic;
                approximated.push_back( { subject, std::format( "view transform '{}': the engine has no such "
                                                                "operator; Filmic is used",
                                                                *row->Transform ) } );
            }
            view.DisplayOneLuminance = *row->LumensPerWatt * std::exp2( -*row->ExposureEV ) / *row->FilmExposure;
            return Common::MakeSuccess( view );
        }

        Common::ResultStr<SourceScene> ReadEntry( const std::filesystem::path& source,
                                                  const std::filesystem::path& entry )
        {
            const auto read = Common::Json::ReadFile<Manifest>( entry / "manifest.json" );
            if ( !read )
                return Common::MakeError<SourceScene>( read.GetError() );
            const Manifest& manifest = read.GetValue();
            if ( manifest.Version != kManifestVersion )
                return Common::MakeFormattedError<SourceScene>( "{}: manifest version {}, the reader reads {}",
                                                                entry.string(), manifest.Version,
                                                                kManifestVersion );

            SourceScene scene;
            scene.Name   = source.stem().string();
            scene.Census = SourceSceneCensus{ manifest.Census.Instances, manifest.Census.Objects,
                                              manifest.Census.UniqueMeshes, manifest.Census.Triangles };

            auto materials = ReadMaterials( manifest, entry );
            if ( !materials )
                return Common::MakeError<SourceScene>( materials.GetError() );
            scene.Materials = materials.ExtractValue();

            const auto placements = Common::Utils::FileSystem::ReadByteFileContent( entry / "placements.bin" );
            if ( !placements )
                return Common::MakeError<SourceScene>( placements.GetError() );
            uint64_t placementCount = 0;
            for ( const ManifestMesh& row : manifest.Meshes )
                placementCount += row.PlacementCount;
            if ( placements.GetValue().size() != placementCount * kMatrixBytes )
                return Common::MakeFormattedError<SourceScene>( "placements.bin holds {} bytes for {} placements",
                                                                placements.GetValue().size(), placementCount );

            uint64_t triangles = 0;
            size_t   matrixAt  = 0;
            for ( const ManifestMesh& row : manifest.Meshes )
            {
                if ( row.PlacementCount == 0 )
                    return Common::MakeFormattedError<SourceScene>( "mesh '{}' has no placement", row.Name );
                uint64_t rowTriangles = 0;
                for ( const ManifestSubmesh& s : row.Submeshes )
                    rowTriangles += s.TriangleCount;
                if ( rowTriangles == 0 )
                {
                    LOG_WARN( "[SourceScene] mesh '{}' has no triangles; it and its {} placement(s) are left out",
                              row.Name, row.PlacementCount );
                    scene.EmptyMeshes.push_back( { row.Name, row.PlacementCount } );
                    matrixAt += row.PlacementCount * kMatrixBytes;
                    continue;
                }
                auto mesh = ReadMesh( row, entry, scene.Materials, triangles );
                if ( !mesh )
                    return Common::MakeError<SourceScene>( mesh.GetError() );
                SourceSceneMesh sceneMesh{ row.Name, mesh.ExtractValue(), {}, row.CastShadows };
                sceneMesh.Placements.resize( row.PlacementCount );
                std::memcpy( sceneMesh.Placements.data(), placements.GetValue().data() + matrixAt,
                             row.PlacementCount * kMatrixBytes );
                matrixAt += row.PlacementCount * kMatrixBytes;
                scene.Meshes.push_back( std::move( sceneMesh ) );
            }

            const size_t meshCount = scene.Meshes.size() + scene.EmptyMeshes.size();
            if ( placementCount != manifest.Census.Instances + manifest.Census.Objects ||
                 meshCount != manifest.Census.UniqueMeshes || triangles != manifest.Census.Triangles )
                return Common::MakeFormattedError<SourceScene>(
                     "{}: read {} placements, {} meshes, {} triangles; the census says {} + {}, {}, {}",
                     entry.string(), placementCount, meshCount, triangles, manifest.Census.Instances,
                     manifest.Census.Objects, manifest.Census.UniqueMeshes, manifest.Census.Triangles );

            for ( const ManifestSun& row : manifest.Suns )
            {
                const auto direction = Vec3( row.Direction );
                const auto color     = Vec3( row.Color );
                if ( !direction || !color )
                    return Common::MakeFormattedError<SourceScene>( "sun '{}' is not three-dimensional",
                                                                    row.Name );
                scene.Suns.push_back(
                     { row.Name, *direction, *color, row.IlluminanceLux, row.AngularDiameterDegrees } );
            }
            if ( manifest.Sky )
            {
                if ( !manifest.Sky->LightingScale )
                    return Common::MakeError<SourceScene>( "the manifest's Sky has no LightingScale" );
                scene.Sky = SourceSceneSky{ InEntry( entry, manifest.Sky->Panorama ), manifest.Sky->RotationDegrees,
                                            manifest.Sky->Intensity, *manifest.Sky->LightingScale };
            }
            auto view = ReadView( manifest.View, scene.Name, scene.Approximated );
            if ( !view )
                return Common::MakeError<SourceScene>( view.GetError() );
            scene.View = view.GetValue();
            for ( const ManifestCamera& row : manifest.Cameras )
            {
                const auto position = Vec3( row.Position );
                const auto forward  = Vec3( row.Forward );
                const auto up       = Vec3( row.Up );
                if ( !position || !forward || !up )
                    return Common::MakeFormattedError<SourceScene>( "camera '{}' is not three-dimensional",
                                                                    row.Name );
                scene.Cameras.push_back(
                     { row.Name, *position, *forward, *up, row.VerticalFovDegrees, row.NearCm, row.FarCm } );
            }
            if ( scene.Cameras.empty() )
                return Common::MakeFormattedError<SourceScene>( "{}: no camera", entry.string() );
            const auto start = Vec3( manifest.PlayerStart );
            if ( !start )
                return Common::MakeFormattedError<SourceScene>( "{}: the player start is not a point",
                                                                entry.string() );
            scene.PlayerStart           = *start;
            scene.PlayerStartYawDegrees = manifest.PlayerStartYawDegrees;
            for ( const ManifestNote& note : manifest.Excluded )
                scene.Excluded.push_back( { note.Subject, note.Reason } );
            for ( const ManifestNote& note : manifest.Approximated )
                scene.Approximated.push_back( { note.Subject, note.Reason } );
            return Common::MakeSuccess( std::move( scene ) );
        }
    } // namespace

    std::vector<std::string> SourceSceneExtensions()
    {
        return { ".blend" };
    }

    Common::ResultStr<SourceScene> ReadSourceScene( const std::filesystem::path& source )
    {
        const auto blend = HashFile( source );
        if ( !blend )
            return Common::MakeError<SourceScene>( blend.GetError() );

        const std::filesystem::path script =
             Common::Constants::Path::EngineDir() / "Resources" / "Import" / "BlendSceneExport.py";
        const auto scriptText = Common::Utils::FileSystem::ReadFileContent( script );
        if ( !scriptText )
            return Common::MakeError<SourceScene>( scriptText.GetError() );

        std::vector<std::string> extensions( std::begin( kTextureSourceExtensions ),
                                             std::end( kTextureSourceExtensions ) );
        std::string              settings = scriptText.GetValue();
        for ( const std::string& extension : extensions )
            settings += '\n' + extension;
        const uint64_t key =
             Common::DDC::MakeKey( kSourceSceneDeriver, blend.GetValue(), settings.data(), settings.size() );
        const std::filesystem::path entry = Common::DDC::PathFor( kSourceSceneDeriver, key );
        if ( const auto writable = Common::DDC::CheckWritable( entry ); !writable )
            return Common::MakeError<SourceScene>( writable.GetError() );

        if ( !IsCurrent( entry ) )
        {
            LOG_INFO( "[SourceScene] exporting {} into {}", source.string(), entry.string() );
            if ( const auto exported = Export( source, script, extensions, entry ); !exported )
                return Common::MakeError<SourceScene>( exported.GetError() );
        }
        return ReadEntry( source, entry );
    }
} // namespace Desert::Editor
