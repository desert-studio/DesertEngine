#include <Editor/Import/Scene/SourceSceneAssets.hpp>
#include <Editor/Import/Scene/SourceSceneCollision.hpp>
#include <Editor/Import/SourceScene.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/AssetMigrate.hpp>
#include <Common/Core/Constants.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/Prefab/PrefabAsset.hpp>
#include <Engine/Audio/ProjectAudioSettingsFile.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Serialization/FoliageType.hpp>
#include <Engine/Core/PlayerStart.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Engine/Core/Serialize/SceneSerializer.hpp>
#include <Engine/ECS/AtmosphereSunLight.hpp>
#include <Engine/ECS/CameraComponent.hpp>
#include <Engine/ECS/DirectionLightComponent.hpp>
#include <Engine/ECS/InstancedStaticMeshComponent.hpp>
#include <Engine/ECS/PlayerStartComponent.hpp>
#include <Engine/ECS/PostProcessVolumeComponent.hpp>
#include <Engine/ECS/SkyboxComponent.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/Graphic/PostProcessing/AutoExposureRules.hpp>
#include <Engine/Physics/ColliderComponent.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>
#include <Engine/World/Foliage/FoliageComponent.hpp>
#include <PhysicsCore/CollisionProfiles.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <glm/gtx/quaternion.hpp>

// THE SCENE OF ONE SOURCE (UE Datasmith's scene actor and its level): placements, light and the game's start,
// built in a Core::Scene of its own and saved through the scene serializer; the editor's open scene is never
// touched. The data arrives in centimetres, Y up: nothing here converts.
namespace Desert::Editor
{
    namespace
    {
        namespace fs = std::filesystem;

        // @p placement as a translation, rotation and scale, when it is one exactly (to 1e-4 of its largest
        // column); nullopt for a sheared placement, which only an instance transform keeps.
        std::optional<ECS::LocalTransform> ExactTransform( const glm::mat4& placement )
        {
            glm::vec3 scale, translation, skew;
            glm::quat rotation;
            glm::vec4 perspective;
            if ( !glm::decompose( placement, scale, rotation, translation, skew, perspective ) )
                return std::nullopt;
            ECS::LocalTransform local;
            local.Translation         = translation;
            local.Rotation            = glm::eulerAngles( rotation );
            local.Scale               = scale;
            const glm::mat4 back      = local.GetTransform();
            const float     tolerance = 1e-4f * std::max( 1.0f, LargestPlacementScale( placement ) );
            for ( int c = 0; c < 3; ++c )
                if ( glm::length( glm::vec3( back[c] - placement[c] ) ) > tolerance )
                    return std::nullopt;
            return local;
        }

        // A camera's rotation from its forward and up (the engine's camera looks down its local -Z).
        glm::vec3 CameraRotation( const SourceSceneCamera& camera )
        {
            const glm::vec3 forward = glm::normalize( camera.Forward );
            const glm::vec3 right   = glm::normalize( glm::cross( forward, camera.Up ) );
            const glm::vec3 up      = glm::cross( right, forward );
            return glm::eulerAngles( glm::quat_cast( glm::mat3( right, up, -forward ) ) );
        }

        // @p file's path under the assets root, as an AssetGuidRef names it.
        std::string AssetsRelative( const fs::path& file )
        {
            return file.lexically_normal()
                 .lexically_relative( Common::Constants::Path::ASSETS_PATH.lexically_normal() )
                 .generic_string();
        }

        // @p root as the folder a key is spelled under (a trailing separator dropped), as PlanMigration takes it.
        fs::path KeyRoot( const fs::path& root )
        {
            const fs::path normal = root.lexically_normal();
            return normal.has_filename() ? normal : normal.parent_path();
        }

        // What Play needs for the pawn besides its prefab, listed whole: every file of the prefab's closure
        // (scripts, animation graph, meshes, materials; Common::Content::PlanMigration, closure only), the
        // project's audio table and its Default sound class, and the collision register with the Camera trace
        // channel the spring arm probes. One refusal names every gap.
        Common::ResultStr<bool> PawnPrerequisites( const std::string& key )
        {
            std::vector<std::string>        missing;
            Common::Content::MigrationRoots roots;
            roots.SourceAssets = KeyRoot( Common::Constants::Path::ASSETS_PATH );
            roots.EngineRoot   = KeyRoot( Common::Constants::Path::RESOURCE_PATH );
            if ( const auto plan = Common::Content::PlanMigration( roots, key ); !plan )
                missing.push_back( plan.GetError() );
            else
                for ( const Common::Content::PlannedFile& row : plan.GetValue().Files )
                    if ( row.Action == Common::Content::MigrationAction::Refuse )
                        missing.push_back( std::format( "{}: {}", row.Key, row.Reason ) );
            // Both classes the audio table names must be class assets of the project, as SoundClassRegistry::Load
            // asks at Play.
            if ( const auto audio = Audio::ReadProjectAudioSettings(); !audio )
                missing.push_back( audio.GetError() );
            else
                for ( const auto [role, field] : { std::pair{ Audio::ProjectClassRole::Default, "Default" },
                                                   std::pair{ Audio::ProjectClassRole::Media, "Media" } } )
                {
                    const auto soundClass = Audio::ProjectSoundClass( role );
                    if ( !soundClass )
                        missing.push_back( soundClass.GetError() );
                    else if ( Assets::ContentRegistry::KeyForHandle( static_cast<uint64_t>(
                                   Common::Content::HandleForGuid( soundClass.GetValue() ) ) )
                                   .empty() )
                        missing.push_back( std::format( "the {} sound class {} is no asset of the project", field,
                                                        Common::Content::AssetGuidToText( soundClass.GetValue() ) ) );
                }
            const auto profiles = Physics::CollisionProfiles::Read( Common::Constants::Path::PROJECT_CONFIG_PATH /
                                                                    Physics::kCollisionProfilesFileName );
            if ( !profiles )
                missing.push_back( profiles.GetError() );
            else if ( const auto channel =
                           profiles.GetValue().ResolveChannel( Physics::EngineTraceChannels::kCamera );
                      !channel )
                missing.push_back( channel.GetError() );
            if ( missing.empty() )
                return Common::MakeSuccess( true );
            std::string list;
            for ( const std::string& gap : missing )
                list += std::format( "\n  {}", gap );
            return Common::MakeFormattedError<bool>( "default pawn '{}': the project lacks what it needs:{}", key,
                                                     list );
        }

        Common::ResultStr<Assets::AssetHandle> DefaultPawnHandle( const std::string& key )
        {
            using Result         = Assets::AssetHandle;
            const fs::path  path = Common::Constants::Path::ASSETS_PATH / key;
            std::error_code ec;
            if ( !fs::is_regular_file( path, ec ) )
                return Common::MakeFormattedError<Result>( "default pawn '{}': no such prefab under '{}'", key,
                                                           Common::Constants::Path::ASSETS_PATH.generic_string() );
            if ( Assets::ContentRegistry::KindForFile( path ) != Common::Content::ContentKind::Prefab )
                return Common::MakeFormattedError<Result>( "default pawn '{}' is not a prefab", key );
            if ( const auto needs = PawnPrerequisites( key ); !needs )
                return Common::MakeError<Result>( needs.GetError() );
            auto handle = NotedHandleOf( path );
            if ( !handle )
                return Common::MakeFormattedError<Result>( "default pawn '{}': {}", key, handle.GetError() );
            return handle;
        }
    } // namespace

    Common::ResultStr<SourceSceneReport> BuildSourceScene( const SourceScene&       scene,
                                                           const SourceSceneOrigin& origin, ImportManager& manager,
                                                           const std::string&             sceneKey,
                                                           const SourceSceneBuildOptions& options )
    {
        using Result             = SourceSceneReport;
        const fs::path scenePath = Common::Constants::Path::ASSETS_PATH / sceneKey;
        // A refusal leaves no scene under the key: neither a new one nor the previous import's.
        const auto refuse = [&]( std::string reason )
        {
            std::error_code ec;
            fs::remove( scenePath, ec );
            return Common::MakeError<Result>( std::move( reason ) );
        };

        std::optional<Assets::AssetHandle> pawn;
        if ( !options.DefaultPawn.empty() )
        {
            auto handle = DefaultPawnHandle( options.DefaultPawn );
            if ( !handle )
                return refuse( handle.GetError() );
            pawn = handle.GetValue();
        }

        auto assets = WriteSourceSceneAssets( scene, origin, manager, options.ReplaceableMaterials );
        if ( !assets )
            return refuse( assets.GetError() );

        SourceSceneReport report;
        report.Source           = scene.Census;
        report.MeshesWritten    = assets.GetValue().Meshes.size();
        report.MaterialsWritten = assets.GetValue().Materials;
        report.TexturesWritten  = assets.GetValue().Textures;
        report.Excluded         = scene.Excluded;
        report.Approximated     = scene.Approximated;
        uint64_t emptyPlacements = 0;
        for ( const SourceSceneEmptyMesh& empty : scene.EmptyMeshes )
        {
            report.Excluded.push_back(
                 { empty.Name, std::format( "mesh with no triangles; its {} placement(s) are not in the scene",
                                            empty.Placements ) } );
            emptyPlacements += empty.Placements;
        }

        ::Desert::Core::Scene world( scenePath.stem().string(), nullptr, ::Desert::Core::WorldKind::Document );

        // PLACEMENTS: two or more (or one no TRS states) - one foliage field of the mesh's type; one - a static
        // mesh entity. The collision rule (SourceSceneCollision.hpp) decides for both forms.
        const fs::path foliageFolder = Common::Constants::Path::FOLIAGE_TYPE_PATH / scene.Name;
        for ( std::size_t i = 0; i < scene.Meshes.size(); ++i )
        {
            const SourceSceneMesh&      mesh    = scene.Meshes[i];
            const SourceSceneMeshAsset& written = assets.GetValue().Meshes[i];
            if ( mesh.Placements.empty() )
                continue;
            const bool collides =
                 SourceMeshCollides( mesh.Mesh, written.Blends, mesh.Placements, options.MinCollidingSizeCm );
            report.CollidingMeshes += collides ? 1 : 0;

            const std::optional<ECS::LocalTransform> single =
                 mesh.Placements.size() == 1 ? ExactTransform( mesh.Placements.front() ) : std::nullopt;
            if ( single )
            {
                ECS::Entity& entity = world.CreateNewEntity( std::string( mesh.Name ) );
                ECS::SetLocalTransform( *entity.GetRegistry(), entity.GetHandle(), *single );
                ECS::StaticMeshDesc desc;
                desc.MeshHandle  = written.Handle;
                desc.CastShadows = mesh.CastShadows;
                ECS::SetStaticMesh( *entity.GetRegistry(), entity.GetHandle(), desc );
                if ( collides )
                {
                    entity.AddComponent<ECS::ColliderComponent>().Data.Shape = Physics::ShapeType::Mesh;
                    entity.AddComponent<ECS::RigidBodyComponent>().Data.Type = Physics::BodyType::Static;
                }
                ++report.ObjectsWritten;
                continue;
            }

            Assets::Serialization::FoliageTypeData wanted;
            wanted.Kind              = Assets::Serialization::FoliageTypeKind::Mesh;
            wanted.Mesh              = Assets::AssetGuidRef{ Common::Content::AssetGuidToText( written.Guid ),
                                                AssetsRelative( written.Path ) };
            wanted.Collision.Enabled = collides;
            wanted.Collision.Shape   = Assets::Serialization::FoliageCollisionShape::Mesh;
            const auto type =
                 Assets::Serialization::FindOrCreateFoliageTypeFile( foliageFolder, wanted, mesh.Name );
            if ( !type )
                return refuse( std::format( "foliage type of mesh '{}': {}", mesh.Name, type.GetError() ) );
            auto typeHandle = NotedHandleOf( type.GetValue().Path );
            if ( !typeHandle )
                return refuse( std::format( "foliage type of mesh '{}': {}", mesh.Name, typeHandle.GetError() ) );

            ECS::Entity& field = world.CreateNewEntity( std::string( mesh.Name ) );
            field.AddComponent<ECS::FoliageComponent>().FoliageType = typeHandle.GetValue();
            ECS::InstancedStaticMeshDesc ism;
            ism.MeshHandle         = written.Handle;
            ism.InstanceTransforms = mesh.Placements;
            ism.CastShadows        = mesh.CastShadows;
            ECS::SetInstancedStaticMesh( *field.GetRegistry(), field.GetHandle(), ism );
            ++report.FoliageFields;
            report.InstancesWritten += mesh.Placements.size();
        }

        const uint64_t expected = scene.Census.Instances + scene.Census.Objects - emptyPlacements;
        if ( report.InstancesWritten + report.ObjectsWritten != expected )
            return refuse( std::format( "scene '{}': {} instances + {} objects written, the source places {} "
                                        "outside its {} mesh(es) with no triangles",
                                        scene.Name, report.InstancesWritten, report.ObjectsWritten, expected,
                                        scene.EmptyMeshes.size() ) );

        // LIGHT: the brightest sun is the atmosphere's sun (index 0), the next its moon (index 1) - the two
        // directional lights the engine renders (UE: AtmosphereSunLightIndex 0 and 1). A further sun has no
        // light to be and is a report row with its name and illuminance.
        std::vector<SourceSceneSun> suns = scene.Suns;
        std::stable_sort( suns.begin(), suns.end(), []( const SourceSceneSun& a, const SourceSceneSun& b )
                          { return a.IlluminanceLux > b.IlluminanceLux; } );
        for ( std::size_t i = 0; i < suns.size(); ++i )
        {
            const SourceSceneSun& sun = suns[i];
            if ( i >= 2 )
            {
                report.Approximated.push_back(
                     { sun.Name, std::format( "sun of {} lux: the engine renders two atmosphere lights; not written",
                                              sun.IlluminanceLux ) } );
                continue;
            }
            ECS::Entity& entity                = world.CreateNewEntity( std::string( sun.Name ) );
            auto&        light                 = entity.AddComponent<ECS::DirectionLightComponent>();
            light.Data.Color                   = sun.Color;
            light.Data.Intensity               = sun.IlluminanceLux;
            light.Data.SourceAngle             = sun.AngularDiameterDegrees;
            light.Data.AtmosphereSunLight      = true;
            light.Data.AtmosphereSunLightIndex = static_cast<int>( i );
            ECS::AimDirectionalLight( *entity.GetRegistry(), entity.GetHandle(), sun.Direction );
        }
        if ( scene.Sky )
        {
            auto sky = WriteSourceSceneSkybox( *scene.Sky, scene.Name, manager );
            if ( !sky )
                return refuse( sky.GetError() );
            ECS::Entity& entity = world.CreateNewEntity( "Sky" );
            auto&        box    = entity.AddComponent<ECS::SkyboxComponent>();
            box.SkyboxHandle    = sky.GetValue();
            box.Rotation        = scene.Sky->RotationDegrees;
            box.Intensity       = scene.Sky->Intensity;
            box.LightingScale   = scene.Sky->LightingScale;
        }

        // VIEW: the level's base grade is the source's - an unbound volume with its operator and a manual
        // exposure that maps View.DisplayOneLuminance to 1.0, as the source does before its curve
        // (EV100 = LuminanceToEV100( kExposureMiddleGrey * L ), the inverse of ManualExposureScale).
        {
            ECS::Entity& entity                      = world.CreateNewEntity( "PostProcess" );
            auto&        volume                      = entity.AddComponent<ECS::PostProcessVolumeComponent>();
            volume.Data.Unbound                      = true;
            volume.Data.Settings.AutoExposure        = false;
            volume.Data.Settings.ManualExposureEV100 = Graphic::LuminanceToEV100( Graphic::kExposureMiddleGrey *
                                                                                  scene.View.DisplayOneLuminance );
            volume.Data.Settings.AutoExposureBias    = 0.0f;
            volume.Data.Settings.Tonemapper          = scene.View.Tonemapper;
        }

        // GAME: the cameras (the active one first, the one Play looks through when no pawn takes the view),
        // the PlayerStart and the pawn Play spawns there.
        for ( std::size_t i = 0; i < scene.Cameras.size(); ++i )
        {
            const SourceSceneCamera& source = scene.Cameras[i];
            ECS::Entity&             entity = world.CreateNewEntity( std::string( source.Name ) );
            ECS::LocalTransform      local;
            local.Translation = source.Position;
            local.Rotation    = CameraRotation( source );
            ECS::SetLocalTransform( *entity.GetRegistry(), entity.GetHandle(), local );
            auto& camera                      = entity.AddComponent<ECS::CameraComponent>();
            camera.Data.FOV                   = source.VerticalFovDegrees;
            camera.Data.Near                  = source.NearCm;
            camera.Data.Far                   = source.FarCm;
            camera.Data.AutoActivateForPlayer = i == 0;
        }
        // The PlayerStart is the capsule's centre (UE APlayerStart): the ground point lifted by half the default
        // pawn's height, read from its prefab's CharacterController (Core::DefaultPawnCapsule, the one home).
        const auto assetManager = std::make_shared<Assets::AssetManager>();
        float      lift         = 0.0f;
        if ( pawn )
        {
            world.GetSettings().DefaultPawn = *pawn;
            const auto prefab               = assetManager->CreateAsset<Assets::PrefabAsset>(
                 Common::Filepath( Common::Constants::Path::ASSETS_PATH / options.DefaultPawn ) );
            if ( !prefab || prefab->GetMetadata().Handle != *pawn )
                return refuse( std::format( "default pawn '{}' did not load under its handle {}",
                                            options.DefaultPawn, static_cast<uint64_t>( *pawn ) ) );
            const auto capsule = ::Desert::Core::DefaultPawnCapsule( world, *assetManager );
            if ( !capsule )
                return refuse( capsule.GetError() );
            if ( capsule.GetValue() )
                lift = 0.5f * capsule.GetValue()->Height;
            else
                report.Approximated.push_back(
                     { "PlayerStart", std::format( "default pawn '{}' has no character controller: the start is "
                                                   "the ground point",
                                                   options.DefaultPawn ) } );
        }
        else
            report.Approximated.push_back(
                 { "PlayerStart", "no default pawn: the start is the ground point, lifted by no capsule" } );
        {
            ECS::Entity&        entity = world.CreateNewEntity( "PlayerStart" );
            ECS::LocalTransform local;
            local.Translation = scene.PlayerStart + glm::vec3( 0.0f, lift, 0.0f );
            local.Rotation    = { 0.0f, glm::radians( scene.PlayerStartYawDegrees ), 0.0f };
            ECS::SetLocalTransform( *entity.GetRegistry(), entity.GetHandle(), local );
            entity.AddComponent<ECS::PlayerStartComponent>();
        }

        // The serializer resolves every handle through the content registry; the manager is only its lookup.
        const ::Desert::Core::SceneSerializer serializer( &world, assetManager.get() );
        std::error_code                       ec;
        fs::create_directories( scenePath.parent_path(), ec );
        if ( const auto saved = serializer.SaveToFile( Common::Filepath( scenePath ) ); !saved )
            return refuse( std::format( "scene '{}' could not be written: {}", scenePath.generic_string(),
                                        saved.GetError() ) );
        Assets::ContentRegistry::NoteFile( scenePath );
        return Common::MakeSuccess( std::move( report ) );
    }
} // namespace Desert::Editor
