#include "AssetCommands.hpp"

#include <Editor/Core/ActorDropPlacement.hpp>
#include <Editor/Core/Commands/SceneCommands.hpp>
#include <Editor/Core/ContentCreateCommands.hpp>
#include <Editor/Core/Selection/SelectionManager.hpp>
#include <Editor/Core/SkeletonAssignPalette.hpp>
#include <Editor/Import/ImportOptionsDialog.hpp>
#include <Editor/Panels/AnimationEditor/SkeletonReferenceSlots.hpp>
#include <Editor/Panels/FileExplorer/ContentBrowserCommands.hpp>
#include <Editor/Panels/FileExplorer/FileExplorerPanel.hpp>
#include <Editor/Panels/FileExplorer/MigrateDialog.hpp>
#include <Editor/Panels/ViewportPanel/ViewportPanel.hpp>
#include <Editor/Panels/WorldPartition/WorldPartitionPanel.hpp>
#include <array>
#include <Editor/Widgets/ThumbnailEdit.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Mesh/AnimationAsset.hpp>
#include <Engine/Assets/Mesh/SkinnedMeshAsset.hpp>
#include <Engine/Assets/Serialization/AnimationClipWrite.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Core/Serialize/WorldPartitionConversion.hpp>
#include <Projects/WorldPartitionSettings.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <optional>
#include <set>
#include <utility>

namespace Desert::Editor
{
    const std::vector<std::filesystem::path>& AssetFileCensus::Files() const
    {
        if ( !m_Taken )
        {
            m_Files = Common::Utils::FileSystem::ListFilesRecursive( Common::Constants::Path::ASSETS_PATH );
            m_Taken = true;
        }
        return m_Files;
    }

    AssetCommands::AssetCommands( FileExplorerPanel* const& explorer, WorldPartitionPanel* const& worldPartition,
                                  const std::shared_ptr<::Desert::Core::Scene>&          mainScene,
                                  const std::shared_ptr<::Desert::Assets::AssetManager>& assets,
                                  const AssetFileCensus& files, ActiveCamera activeCamera, ShowFolder showFolder )
         : m_Explorer( &explorer ), m_WorldPartition( &worldPartition ), m_MainSceneSlot( &mainScene ),
           m_AssetsSlot( &assets ), m_Files( &files ), m_ActiveCamera( std::move( activeCamera ) ),
           m_ShowFolder( std::move( showFolder ) )
    {
    }

    void AssetCommands::AppendSelectionCommands( std::vector<PaletteCommand>& commands )
    {
        // Switching a world on (UE's "Convert Level to World Partition"). Offered UNCONDITIONALLY, unlike
        // the panel's button: a command that vanishes from the palette cannot tell the user WHY it is not
        // available, and the refusal this one returns names the scene and the grids it already has.
        commands.push_back( { "Scene", std::string( ::Desert::Core::Rules::kConvertToWorldPartitionLabel ), [this]
                              {
                                  if ( WorldPartition() == nullptr )
                                      return Common::MakeError( "convert to World Partition: the World "
                                                                "Partition window does not exist" );
                                  return WorldPartition()->ConvertSceneToWorldPartition();
                              } } );
        // UE's Build > Build HLODs (WorldPartitionHLODBuilder): the stale HLODs of the saved world built and
        // saved beside it; force all rebuilds every one; Save and build saves the scene first; Delete HLODs
        // removes them (UE's -DeleteHLODs).
        const std::array<std::pair<std::string_view, int>, 4> hlodEntries{ {
             { ::Desert::Core::Rules::kBuildHLODsLabel, 0 },
             { ::Desert::Core::Rules::kBuildAllHLODsLabel, 1 },
             { ::Desert::Core::Rules::kSaveAndBuildHLODsLabel, 2 },
             { ::Desert::Core::Rules::kDeleteHLODsLabel, 3 },
        } };
        for ( const auto& [label, which] : hlodEntries )
            commands.push_back( { "Scene", std::string( label ), [this, label = label, which = which]
                                  {
                                      if ( WorldPartition() == nullptr )
                                          return Common::MakeError( std::format(
                                               "{}: the World Partition window does not exist", label ) );
                                      switch ( which )
                                      {
                                          case 0:
                                              return WorldPartition()->BuildHLODs();
                                          case 1:
                                              return WorldPartition()->BuildHLODs( HLODBuildOptions{ true } );
                                          case 2:
                                              return WorldPartition()->SaveAndBuildHLODs();
                                          default:
                                              return WorldPartition()->DeleteHLODs();
                                      }
                                  } } );
        // Project Settings > Engine > World Partition in steps (UE sets wp.Runtime.BlockOnSlowStreaming as a console
        // variable): the project layer of Config/Engine.json written through the panel's validated save; streaming
        // reads it as Play begins.
        for ( const bool block : { true, false } )
            commands.push_back(
                 { "Project Settings",
                   std::format( "World Partition: Block On Slow Streaming {}", block ? "on" : "off" ),
                   [block]() -> Common::BoolResultStr
                   {
                       auto settings                 = ::Desert::Project::ProjectWorldPartitionSettings();
                       settings.BlockOnSlowStreaming = block;
                       return ::Desert::Project::SaveWorldPartitionSettings( settings );
                   } } );
        for ( const std::uint32_t loads : { 1u, 2u, 4u, 8u } )
            commands.push_back( { "Project Settings",
                                  std::format( "World Partition: Max Concurrent Loads {}", loads ),
                                  [loads]() -> Common::BoolResultStr
                                  {
                                      auto settings = ::Desert::Project::ProjectWorldPartitionSettings();
                                      settings.MaxConcurrentLoads = loads;
                                      return ::Desert::Project::SaveWorldPartitionSettings( settings );
                                  } } );
        // The World Partition window's Refresh: the map, its held cells and its HLOD overlay read again from the
        // world's saved files (after a save, a cell whose records changed shows its HLOD stale).
        commands.push_back( { "Scene", std::string( "World Partition: Refresh" ), [this]() -> Common::BoolResultStr
                              {
                                  if ( WorldPartition() == nullptr )
                                      return Common::MakeError( "World Partition: Refresh: the World Partition "
                                                                "window does not exist" );
                                  WorldPartition()->Refresh();
                                  return Common::MakeSuccess( true );
                              } } );
        // UE's Build > Build Minimap (UWorldPartitionMiniMapBuilder): the saved world captured from above, tile by
        // tile with each tile's region loaded, into <stem>_MiniMap.detex, referenced from the WorldPartition block.
        commands.push_back( { "Scene", std::string( "Build Minimap" ), [this]() -> Common::BoolResultStr
                              {
                                  if ( WorldPartition() == nullptr )
                                      return Common::MakeError( "Build Minimap: the World Partition window does "
                                                                "not exist" );
                                  return WorldPartition()->BuildMiniMap();
                              } } );

        // The World Partition window's region buttons (UE's "Load Region from Selection" / "Unload All" /
        // "Load All" in the World Partition editor), offered unconditionally for the same reason as Convert.
        const std::array<std::pair<const char*, int>, 3> regionEntries{ {
             { "World Partition: Load Region (map selection)", 0 },
             { "World Partition: Unload All", 1 },
             { "World Partition: Load All", 2 },
        } };
        for ( const auto& [label, which] : regionEntries )
            commands.push_back( { "Scene", std::string( label ), [this, which = which]
                                  {
                                      if ( WorldPartition() == nullptr )
                                          return Common::MakeError( "load region: the World Partition window "
                                                                    "does not exist" );
                                      if ( which == 0 )
                                          return WorldPartition()->LoadSelectedRegion();
                                      return WorldPartition()->LoadRegion(
                                           WorldPartitionPanel::RegionRequest{ {}, which == 2 } );
                                  } } );

        // UE's Show HLODs (WP-EDITOR-HLOD; the window's checkbox, View > Show > HLODs): this user's preference.
        for ( const bool show : { true, false } )
            commands.push_back(
                 { "Scene", std::string( show ? "World Partition: Show HLODs" : "World Partition: Hide HLODs" ),
                   [show]
                   {
                       WorldPartitionPanel::SetShowHLODs( show );
                       return BOOLSUCCESS;
                   } } );

        // The Data Layers section's Loaded toggle (UE's Data Layer Outliner), one pair per layer of the world the
        // window follows: what the editor holds of the world again, under this user's changed layer state.
        if ( WorldPartition() != nullptr )
            for ( const std::string& layer : WorldPartition()->DataLayerNames() )
                for ( const bool load : { true, false } )
                    commands.push_back( { "Scene",
                                          std::format( "World Partition: {} data layer {}",
                                                       load ? "Load" : "Unload", layer ),
                                          [this, layer, load]
                                          {
                                              if ( WorldPartition() == nullptr )
                                                  return Common::MakeError( "data layer: the World Partition "
                                                                            "window does not exist" );
                                              return WorldPartition()->SetDataLayerLoaded( layer, load );
                                          } } );

        // The World Partition window's Loaders (WP-LOADER-ADAPTERS; UE's World Partition editor, its Location
        // Volumes and loader adapters): the selection's actions, a Load / Unload pair per Location Volume of the
        // scene, and Load / Unload / Remove per row of the Loaders list, named as the row is.
        const auto worldPartitionEntry =
             [this, &commands]( std::string                                                  label,
                                std::function<Common::BoolResultStr( WorldPartitionPanel& )> run )
        {
            commands.push_back( { "Scene", std::move( label ),
                                  [this, run = std::move( run )]() -> Common::BoolResultStr
                                  {
                                      if ( WorldPartition() == nullptr )
                                          return Common::MakeError( "World Partition: the World Partition window "
                                                                    "does not exist" );
                                      return run( *WorldPartition() );
                                  } } );
        };
        const auto selection = []() -> std::vector<Common::UUID>
        { return ::Desert::Editor::Core::SelectionManager::GetSelection(); };
        worldPartitionEntry( "World Partition: Add Location Volume",
                             []( WorldPartitionPanel& panel ) { return panel.AddLocationVolume(); } );
        worldPartitionEntry( "World Partition: Load Region from Selection",
                             [selection]( WorldPartitionPanel& panel )
                             { return panel.LoadRegionFromSelection( selection() ); } );
        worldPartitionEntry( "World Partition: Unload Selected", [selection]( WorldPartitionPanel& panel )
                             { return panel.UnloadSelected( selection() ); } );
        worldPartitionEntry( "World Partition: Pin Selected", [selection]( WorldPartitionPanel& panel )
                             { return panel.SetSelectedPinned( selection(), true ); } );
        worldPartitionEntry( "World Partition: Unpin Selected", [selection]( WorldPartitionPanel& panel )
                             { return panel.SetSelectedPinned( selection(), false ); } );
        worldPartitionEntry( "World Partition: Unpin All",
                             []( WorldPartitionPanel& panel ) { return panel.UnpinAll(); } );
        if ( WorldPartition() != nullptr )
        {
            for ( const std::string& volume : WorldPartition()->LocationVolumeNames() )
                for ( const bool load : { true, false } )
                    worldPartitionEntry(
                         std::format( "World Partition: {} location volume {}", load ? "Load" : "Unload", volume ),
                         [volume, load]( WorldPartitionPanel& panel )
                         { return panel.SetLocationVolumeLoaded( volume, load ); } );
            for ( const std::string& loader : WorldPartition()->LoaderNames() )
            {
                for ( const bool load : { true, false } )
                    worldPartitionEntry(
                         std::format( "World Partition: {} loader {}", load ? "Load" : "Unload", loader ),
                         [loader, load]( WorldPartitionPanel& panel )
                         { return panel.SetLoaderLoaded( loader, load ); } );
                worldPartitionEntry( std::format( "World Partition: Remove loader {}", loader ),
                                     [loader]( WorldPartitionPanel& panel )
                                     { return panel.RemoveLoader( loader ); } );
            }
        }

        // The rename dialog on the Assets window's selection, with the registry's referrers listed; the
        // same dialog F2 opens.
        commands.push_back( { "Assets", "Rename the selected asset", [this]
                              {
                                  if ( Explorer() == nullptr )
                                      return Common::MakeError( "rename: the Assets window does not exist" );
                                  return Explorer()->RenameSelected();
                              } } );
        // UE's Asset Actions > Migrate... on the Assets window's ONE selected asset: the «Migrate» window with its
        // closure and the target project; the item menu's entry opens the same window. While it is open, one entry
        // per project beside the checkout (MigrationTargetCandidates) picks that target, as the window's list does.
        commands.push_back( { "Assets", "Migrate\xE2\x80\xA6", [this]
                              {
                                  if ( Explorer() == nullptr )
                                      return Common::MakeError( "Migrate: the Assets window does not exist" );
                                  const std::vector<std::string> selected = Explorer()->SelectionPaths();
                                  if ( selected.size() != 1 )
                                      return Common::MakeFormattedError<bool>(
                                           "Migrate: select ONE asset in the Assets window ('Select asset <key>'); "
                                           "{} asset(s) are selected",
                                           selected.size() );
                                  return Explorer()->Migrate().Open( selected.front() );
                              } } );
        if ( Explorer() != nullptr && Explorer()->Migrate().IsOpen() )
        {
            for ( const std::string& target : Explorer()->Migrate().TargetCandidates() )
            {
                // NOLINTBEGIN(bugprone-exception-escape) - the closure's std::string copy, as the "Open folder"
                // entries below.
                commands.push_back( { "Assets", std::format( "Migrate target: {}", target ),
                                      [this, target] { return Explorer()->Migrate().SetTarget( target ); } } );
                // NOLINTEND(bugprone-exception-escape)
            }
        }
        // REPLACE THE SELECTED ENTITIES WITH THE SELECTED PREFAB — UE's "Replace Selected Actors with", whose
        // subject is likewise the level selection and whose asset is the Content Browser's. Offered whatever
        // is selected, so the refusal names what is missing instead of the entry silently not being there.
        // The second form keeps each entity's own mesh on its instance (SceneCommands.hpp, ReplaceMeshSource).
        for ( const auto& entry :
              { std::pair{ "Replace selected entities with the selected prefab",
                           Commands::ReplaceMeshSource::Prefab },
                std::pair{ "Replace selected entities with the selected prefab, keeping each entity's mesh",
                           Commands::ReplaceMeshSource::KeepEntityMesh } } )
        {
            const Commands::ReplaceMeshSource source = entry.second;
            commands.push_back(
                 { "Entity", entry.first, [this, source]
                   {
                       const std::vector<std::string> assets =
                            Explorer() != nullptr ? Explorer()->SelectionPaths() : std::vector<std::string>{};
                       if ( assets.size() != 1 )
                           return Common::MakeFormattedError<bool>(
                                "Replace with Prefab: select ONE .deprefab in the Assets window "
                                "('Select asset <path>'); {} asset(s) are selected",
                                assets.size() );
                       const auto replaced = Commands::ReplaceWithPrefab(
                            ::Desert::Editor::Core::SelectionManager::GetSelection(), assets.front(), source );
                       if ( !replaced.IsSuccess() )
                           return Common::MakeError<bool>( replaced.GetError() );
                       return Common::MakeSuccess( true );
                   } } );
        }
        // ASSIGN SKELETON (UE's Assign Skeleton on a mesh / clip): the selected .skmesh / .anim against each
        // registered .skeleton, through the Details slot's CheckSkeletonAssignment path — a refusal lists the
        // missing and mis-parented bones and writes nothing. A clip's reference lives in its .anim, so an
        // accepted clip is saved here, as the Animation Editor saves it after the same assignment.
        {
            std::vector<std::string> skeletons;
            for ( const auto& row : Assets::ContentRegistry::Rows( Common::Content::ContentKind::Skeleton ) )
                if ( row.Guid )
                    skeletons.push_back( row.Path.generic_string() );
            const std::vector<std::string> selected =
                 Explorer() != nullptr ? Explorer()->SelectionPaths() : std::vector<std::string>{};
            for ( PaletteCommand& command : Editor::SkeletonAssignPaletteCommands(
                       selected, skeletons, std::bind_front( &AssetCommands::AssignSkeletonFromPalette, this ) ) )
                commands.push_back( std::move( command ) );
        }
        // One command per entry the Assets window shows, as a click would reach it (AF10c). Bound, not a
        // lambda: `bugprone-exception-escape` fires on a parameter-less lambda here (see RunDocumentAction).
        if ( Explorer() != nullptr )
        {
            for ( const bool folders : { false, true } )
            {
                for ( const std::string& path : Explorer()->ShownEntries( folders ) )
                {
                    // The label is the entry's path under the browser's root (ContentLabelPath: "Materials/X.demat",
                    // as "Open folder: <key>" spells a folder), so a command name is the same on every machine;
                    // the click it runs keeps the path the window lists.
                    commands.push_back( { "Assets", std::format( "Select asset {}", Explorer()->ContentLabelPath( path ) ),
                                          std::bind_front( &FileExplorerPanel::SelectEntry,
                                                           std::to_address( Explorer() ), path ) } );
                }
            }
            // UE "Edit Thumbnail" in steps, for the selected models and materials (the tile's drag is the free
            // form). The file name addresses the entry: the selection lives in one folder, so it is unique.
            for ( const auto& subject : Explorer()->SelectedThumbnailSubjects() )
            {
                const std::string file = std::filesystem::path( subject.Asset ).filename().string();
                for ( const Editor::ThumbnailEdit::OrbitStep step : Editor::ThumbnailEdit::kOrbitSteps )
                    commands.push_back( { "Assets",
                                          std::format( "Edit Thumbnail: {} {}", file,
                                                       Editor::ThumbnailEdit::OrbitStepName( step ) ),
                                          std::bind_front( &Editor::ThumbnailEdit::EditOrbitStep,
                                                           std::filesystem::path( subject.OrbitFile ), step ) } );
            }
        }

        // Asset creation, the Assets window's context menu as commands (UE "Add Level Sequence"). Offered
        // whether or not the window exists: the refusal says why, where a missing entry would not.
        for ( PaletteCommand& command : ContentCreatePaletteCommands(
                   [this]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError( "New Level Sequence: the Assets window does not exist" );
                       return Explorer()->CreateNewLevelSequence();
                   },
                   [this]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError( "New Input Action: the Assets window does not exist" );
                       return Explorer()->CreateNewInputAction();
                   },
                   [this]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError(
                                "New Input Mapping Context: the Assets window does not exist" );
                       return Explorer()->CreateNewInputMappingContext();
                   },
                   [this]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError( "New VFX Data Channel: the Assets window does not exist" );
                       return Explorer()->CreateNewVFXDataChannel();
                   },
                   [this]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError( "New VFX Module: the Assets window does not exist" );
                       return Explorer()->CreateNewVFXModule();
                   } ) )
            commands.push_back( std::move( command ) );
        // One entry per engine VFX system template — the template list is the folder's, so a new template file
        // is a new entry with no code.
        for ( const std::filesystem::path& templateFile : NewAssetMenu::VFXSystemTemplates() )
            commands.push_back(
                 { "Assets", std::format( "{}: {}", kNewVFXSystemFromTemplateLabel, templateFile.stem().string() ),
                   [this, templateFile]
                   {
                       if ( Explorer() == nullptr )
                           return Common::MakeError(
                                "New VFX System from Template: the Assets window does not exist" );
                       return Explorer()->CreateVFXSystemFromTemplate( templateFile );
                   } } );
    }

    void AssetCommands::AppendImportCommands( std::vector<PaletteCommand>& commands )
    {
        const std::vector<std::filesystem::path>& assetFiles = m_Files->Files();
        // THE MESH (AND PREFAB) DROP WITHOUT A MOUSE: one entry per model source or prefab, running the viewport's
        // own drop body at the surface the active view's centre looks at. The control channel had "Place a cube"
        // and nothing that exercised MeshDnD — AL1-5b could not check a dropped mesh for in-frame reads.
        for ( const std::filesystem::path& file : assetFiles )
        {
            std::string ext = file.extension().string();
            std::transform( ext.begin(), ext.end(), ext.begin(),
                            []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );
            const bool isPrefab = ext == Common::Constants::Extensions::PREFAB_EXTENSION;
            if ( !isPrefab && ext != ".fbx" && ext != ".obj" && ext != ".gltf" && ext != ".glb" &&
                 ext != ".blend" )
                continue;
            const std::string path = file.generic_string();
            const std::string label =
                 std::format( "Drop into the viewport: {}",
                              file.lexically_relative( Common::Constants::Path::ASSETS_PATH ).generic_string() );
            // A PREFAB DROPS THROUGH THE VIEWPORT'S OWN PREFAB DROP (the mouse's PrefabFile payload body): its
            // root lands on the surface the view centre meets, and that placement is the instance's root
            // transform.
            if ( isPrefab )
            {
                // NOLINTBEGIN(bugprone-exception-escape)
                commands.push_back(
                     { "Assets", label, [this, path]
                       {
                           ::Desert::Core::EditorCamera* camera = ActiveEditorCamera();
                           if ( camera == nullptr || !MainScene() )
                               return PaletteCommandOutcome( false, "no viewport camera or no scene" );
                           const Common::Math::Ray    ray( camera->GetPosition(), camera->GetDirection() );
                           ::Desert::Core::RaycastHit hit;
                           const bool                 met     = MainScene()->Raycast( ray, hit );
                           const auto                 dropped = ViewportPanel::DropPrefabIntoActiveViewport(
                                path, met ? std::optional<glm::vec3>( hit.Point ) : std::nullopt );
                           if ( !dropped )
                               return Common::MakeError<bool>( dropped.GetError() );
                           return PaletteCommandDone();
                       } } );
                // NOLINTEND(bugprone-exception-escape)
                continue;
            }
            // The same clang-tidy 18 finding as the folder entries below: the closure's implicit copy of
            // `path`, which std::function needs.
            // NOLINTBEGIN(bugprone-exception-escape)
            commands.push_back(
                 { "Assets", label, [this, path]
                   {
                       ::Desert::Core::EditorCamera* camera = ActiveEditorCamera();
                       if ( camera == nullptr || !MainScene() )
                           return PaletteCommandOutcome( false, "no viewport camera or no scene" );
                       // The view centre's ray: the surface it meets, or UE's background drop distance.
                       const Common::Math::Ray    ray( camera->GetPosition(), camera->GetDirection() );
                       ::Desert::Core::RaycastHit hit;
                       const bool                 met     = MainScene()->Raycast( ray, hit );
                       const auto                 dropped = ViewportPanel::DropMeshIntoActiveViewport(
                            path, ActorDrop::TargetFor( met ? std::optional<glm::vec3>( hit.Point ) : std::nullopt,
                                                        hit.Normal, ray.Origin, ray.Direction ) );
                       if ( !dropped )
                           return Common::MakeError<bool>( dropped.GetError() );
                       return PaletteCommandDone();
                   } } );
            // NOLINTEND(bugprone-exception-escape)
        }
        // THE IMPORT OPTIONS WINDOW WITHOUT A MOUSE: its three buttons, each running the button's own body.
        const auto importOptionsCommand = [&commands]( const char* label, Common::BoolResultStr ( *answer )() )
        {
            commands.push_back( { "Assets", label, [answer]
                                  {
                                      if ( const auto answered = answer(); !answered )
                                          return Common::MakeError<bool>( answered.GetError() );
                                      return PaletteCommandDone();
                                  } } );
        };
        importOptionsCommand( "Import Options: Import", [] { return ImportOptions::ConfirmImport( false ); } );
        importOptionsCommand( "Import Options: Import All", [] { return ImportOptions::ConfirmImport( true ); } );
        importOptionsCommand( "Import Options: Cancel", [] { return ImportOptions::CancelImport(); } );
        // ITS FIELDS WITHOUT A MOUSE: the same edits the fields make (ImportOptions::SetShown*), on the options
        // the window shows. Uniform Scale offers the unit conversions (metres, decimetres, centimetres, ...).
        for ( const float scale : { 0.01f, 0.1f, 1.0f, 10.0f, 100.0f } )
            commands.push_back( { "Assets", std::format( "Import Options: Uniform Scale {}", scale ),
                                  [scale] { return ImportOptions::SetShownUniformScale( scale ); } } );
        for ( const auto& [label, axis] :
              { std::pair{ "From File", Assets::MeshSourceUpAxis::FromFile },
                std::pair{ "Y", Assets::MeshSourceUpAxis::Y }, std::pair{ "Z", Assets::MeshSourceUpAxis::Z } } )
            commands.push_back( { "Assets", std::format( "Import Options: Up Axis {}", label ),
                                  [axis] { return ImportOptions::SetShownUpAxis( axis ); } } );
        for ( const bool on : { true, false } )
            commands.push_back( { "Assets", std::format( "Import Options: Combine Meshes {}", on ? "on" : "off" ),
                                  [on] { return ImportOptions::SetShownCombineMeshes( on ); } } );
        for ( const bool on : { true, false } )
            commands.push_back( { "Assets",
                                  std::format( "Import Options: Virtual Geometry {}", on ? "on" : "off" ),
                                  [on] { return ImportOptions::SetShownVirtualGeometry( on ); } } );
        for ( const bool on : { true, false } )
            commands.push_back( { "Assets", std::format( "Import Options: Preserve Area {}", on ? "on" : "off" ),
                                  [on] { return ImportOptions::SetShownPreserveArea( on ); } } );
        for ( const auto mode : { Assets::MeshDisplacementMode::None, Assets::MeshDisplacementMode::Runtime,
                                  Assets::MeshDisplacementMode::Baked } )
            commands.push_back(
                 { "Assets",
                   std::format( "Import Options: Displacement {}", Assets::MeshDisplacementModeName( mode ) ),
                   [mode] { return ImportOptions::SetShownDisplacement( mode ); } } );
        // UE's Content Browser > Asset Actions > Reimport (and the Import Settings fields Reimport imports with):
        // over the assets SELECTED IN THE CONTENT BROWSER, the RMB item's and the Import Settings button's own
        // ImportOptions bodies. Without a selected asset each is unavailable and says why; an asset with no import
        // source is refused by name by the body it reaches.
        const auto selectedAssets = [this]() -> Common::ResultStr<std::vector<std::string>>
        {
            if ( Explorer() == nullptr )
                return Common::MakeError<std::vector<std::string>>( "the Content Browser is not open" );
            std::vector<std::string> selected = Explorer()->SelectionPaths();
            if ( selected.empty() )
                return Common::MakeError<std::vector<std::string>>(
                     "no asset is selected in the Content Browser" );
            return Common::MakeSuccess( std::move( selected ) );
        };
        // One body over every selected asset; the first refusal is the command's answer, the others still run.
        const auto overSelectedAssets =
             [selectedAssets]( const std::function<Common::BoolResultStr( const std::filesystem::path& )>& body )
             -> Common::BoolResultStr
        {
            const auto assets = selectedAssets();
            if ( !assets )
                return Common::MakeError<bool>( assets.GetError() );
            Common::BoolResultStr outcome = PaletteCommandDone();
            for ( const std::string& asset : assets.GetValue() )
                if ( const auto done = body( asset ); !done && outcome )
                    outcome = Common::MakeError<bool>( std::format( "'{}': {}", asset, done.GetError() ) );
            return outcome;
        };
        // The Content Browser's commands — the item context menu's rows, the same executor (UE's
        // FContentBrowserCommands). Reimport over the selection is "Content Browser / Reimport".
        if ( Explorer() != nullptr )
            for ( const Editor::ContentBrowserCommand command : Editor::kContentBrowserCommandOrder )
                commands.push_back( { std::string( Editor::CommandInfo( command ).Context ),
                                      std::string( Editor::CommandInfo( command ).Label ),
                                      std::bind_front( &FileExplorerPanel::RunCommand,
                                                       std::to_address( Explorer() ), command ) } );
        // UE's SyncBrowserToFolders / SyncBrowserToAssets: the label carries the path (as "Select asset <path>"
        // does), one entry per folder / file under the browser's root, so a client reaches any asset.
        if ( Explorer() != nullptr )
        {
            for ( const std::string& folder : Explorer()->ContentFolders() )
                commands.push_back( { std::string( Editor::kContentBrowserContext ),
                                      Editor::ContentBrowserPathLabel( Editor::kGoToFolderLabel,
                                                                       Explorer()->ContentLabelPath( folder ) ),
                                      std::bind_front( &FileExplorerPanel::GoToFolder,
                                                       std::to_address( Explorer() ), folder ) } );
            for ( const std::string& file : Explorer()->ContentFiles() )
                commands.push_back(
                     { std::string( Editor::kContentBrowserContext ),
                       Editor::ContentBrowserPathLabel( Editor::kSyncToAssetLabel,
                                                        Explorer()->ContentLabelPath( file ) ),
                       std::bind_front( &FileExplorerPanel::SyncToAsset, std::to_address( Explorer() ), file ) } );
        }
        for ( const float scale : { 0.01f, 0.1f, 1.0f, 10.0f, 100.0f } )
            commands.push_back( { "Assets", std::format( "Import Settings: Uniform Scale {}", scale ),
                                  [overSelectedAssets, scale]
                                  {
                                      return overSelectedAssets(
                                           [scale]( const std::filesystem::path& asset )
                                           { return ImportOptions::SetSectionUniformScale( asset, scale ); } );
                                  } } );
        for ( const auto& [label, axis] :
              { std::pair{ "From File", Assets::MeshSourceUpAxis::FromFile },
                std::pair{ "Y", Assets::MeshSourceUpAxis::Y }, std::pair{ "Z", Assets::MeshSourceUpAxis::Z } } )
            commands.push_back(
                 { "Assets", std::format( "Import Settings: Up Axis {}", label ), [overSelectedAssets, axis]
                   {
                       return overSelectedAssets( [axis]( const std::filesystem::path& asset )
                                                  { return ImportOptions::SetSectionUpAxis( asset, axis ); } );
                   } } );
        // UE's Asset Actions > Nanite > Enable / Disable over the selected static meshes: the asset's own flag,
        // its clusters cooked (or dropped) and every entity that draws it rebuilt now (SetStoredVirtualGeometry).
        for ( const bool on : { true, false } )
            commands.push_back( { "Assets", std::format( "Static Mesh: Virtual Geometry {}", on ? "on" : "off" ),
                                  [overSelectedAssets, on]
                                  {
                                      return overSelectedAssets(
                                           [on]( const std::filesystem::path& asset )
                                           { return ImportOptions::SetStoredVirtualGeometry( asset, on ); } );
                                  } } );
        for ( const bool on : { true, false } )
            commands.push_back( { "Assets", std::format( "Static Mesh: Preserve Area {}", on ? "on" : "off" ),
                                  [overSelectedAssets, on]
                                  {
                                      return overSelectedAssets(
                                           [on]( const std::filesystem::path& asset )
                                           { return ImportOptions::SetStoredPreserveArea( asset, on ); } );
                                  } } );
    }

    void AssetCommands::AppendFolderCommands( std::vector<PaletteCommand>& commands )
    {
        const std::vector<std::filesystem::path>& assetFiles = m_Files->Files();
        // FOLDERS, one "Open folder: <path under the assets root>" entry each (the ONE folder command — the
        // Assets window's own per-shown-folder duplicate that took an absolute path is gone): brings the Assets
        // browser forward ON that folder. Derived from the SAME content enumeration as the "Open" entries above
        // (every folder that holds content, each ancestor up to the assets root included), not from a second walk
        // of the disk: that one call sees a mounted .dpak as well as loose files, and the ContentScanners gate
        // holds every content walk to it. A folder with no file anywhere beneath it is therefore not offered,
        // which is the packaged project's truth too. The label is the path under the assets root.
        {
            const std::filesystem::path assetsRoot =
                 std::filesystem::path( Common::Constants::Path::ASSETS_PATH ).lexically_normal();
            std::set<std::string> folders;
            for ( const std::filesystem::path& file : assetFiles )
            {
                std::error_code             ec;
                const std::filesystem::path rel =
                     std::filesystem::relative( file, Common::Constants::Path::ASSETS_PATH, ec );
                if ( ec || rel.empty() || *rel.begin() == std::filesystem::path( ".." ) )
                    continue; // not under the assets root (the enumeration's contract, but not trusted blind)
                for ( std::filesystem::path dir = rel.parent_path(); !dir.empty(); dir = dir.parent_path() )
                    folders.insert( dir.generic_string() );
            }
            for ( const std::string& label : folders )
            {
                const std::string folder = ( assetsRoot / label ).generic_string();
                // clang-tidy 18 reports every palette lambda that captures a std::string by copy (the "Open",
                // "Menu" and "Open Scene" entries above and below draw the same finding): it blames the
                // closure's implicit copy, which std::function needs; nothing in the body throws.
                // NOLINTBEGIN(bugprone-exception-escape)
                commands.push_back( { "Assets", std::format( "Open folder: {}", label ),
                                      [this, folder] { return ShowFolderInBrowser( folder ); } } );
                // NOLINTEND(bugprone-exception-escape)
            }
        }
    }

    Common::BoolResultStr AssetCommands::AssignSkeletonFromPalette( const std::string& subject,
                                                                    const std::string& skeleton ) const
    {
        using Common::Content::ContentKind;
        std::optional<Common::Content::AssetGuid> guid;
        for ( const auto& row : Assets::ContentRegistry::Rows( ContentKind::Skeleton ) )
            if ( row.Guid && row.Path.generic_string() == skeleton )
                guid = *row.Guid;
        if ( !guid )
            return Common::MakeError(
                 std::format( "Assign Skeleton: '{}' is not a registered .skeleton", skeleton ) );
        const std::filesystem::path path( subject );
        auto                        load = [&]<typename T>() -> Common::ResultStr<std::shared_ptr<T>>
        {
            auto asset = Manager()->FindByPath<T>( path );
            if ( !asset )
                asset = Manager()->CreateAsset<T>( path, false );
            if ( !asset )
                return Common::MakeError<std::shared_ptr<T>>(
                     std::format( "Assign Skeleton: '{}' could not be registered", subject ) );
            if ( const auto loaded = asset->EnsureLoaded( *Manager() ); !loaded )
                return Common::MakeError<std::shared_ptr<T>>(
                     std::format( "Assign Skeleton: '{}' would not load: {}", subject, loaded.GetError() ) );
            return Common::MakeSuccess( std::shared_ptr<T>( std::move( asset ) ) );
        };
        if ( path.extension() == ".skmesh" )
        {
            const auto mesh = load.template operator()<Assets::SkinnedMeshAsset>();
            if ( !mesh )
                return Common::MakeError( mesh.GetError() );
            return SkeletonSlots::AssignMeshSkeleton( *Manager(), *mesh.GetValue(), *guid );
        }
        const auto clip = load.template operator()<Assets::AnimationAsset>();
        if ( !clip )
            return Common::MakeError( clip.GetError() );
        if ( auto assigned = SkeletonSlots::AssignClipSkeleton( *Manager(), *clip.GetValue(), *guid ); !assigned )
            return assigned;
        return Assets::Serialization::SaveClipToFile( path, clip.GetValue()->GetClip() );
    }
} // namespace Desert::Editor
