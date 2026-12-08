#include "Editor/LevelEditor/ControlService.hpp"

#include "Editor/Baking/MaterialBaking.hpp"
#include "Editor/Baking/MeshImpostorBaking.hpp"

#include "Editor/Core/AssetOpen.hpp"
#include "Editor/Core/EditorPreferences.hpp"
#include "Editor/Core/Commands/CommandRegistry.hpp"
#include "Editor/Panels/Landscape/LandscapeLayerCommands.hpp"
#include "Editor/Core/Commands/SceneCommands.hpp"
#include "Editor/Core/Commands/WorldPartitionEditCommand.hpp"
#include "Editor/Panels/ViewportPanel/ViewportPanel.hpp"
#include "Editor/Panels/WorldPartition/WorldPartitionPanel.hpp"
#include "Editor/Core/Control/ControlDispatch.hpp"
#include "Editor/Core/Control/InputInjection.hpp"
#include <Engine/Graphic/SceneRenderState.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Scripting/ScriptEngine.hpp>
#include "Editor/Core/Control/PointerDrag.hpp"
#include "Editor/Core/ControlNudgeRequest.hpp"
#include "Editor/Core/DocumentWell.hpp"
#include "Editor/Core/PanelRegistry.hpp"
#include "Editor/Core/Selection/AuthoringContext.hpp"
#include "Editor/Core/Selection/ModelingState.hpp"
#include "Editor/Core/Selection/ModelingStateProperties.hpp"
#include "Editor/Panels/Foliage/FoliageToolProperties.hpp"
#include "Editor/Panels/FileExplorer/MigrateDialog.hpp"
#include "Editor/Import/SourceScene.hpp"
#include "Editor/Core/Selection/ViewportMode.hpp"
#include "Editor/Core/Selection/SelectionManager.hpp"
#include "Editor/Core/Selection/UIPreview.hpp"
#include "Editor/Core/SubjectEditorRegistry.hpp"
#include "Editor/Core/SubjectOpenRequest.hpp"
#include "Editor/Core/ViewportCameraProperties.hpp"
#include "Editor/LevelEditor/DocumentHost.hpp"
#include "Editor/LevelEditor/PlaySession.hpp"
#include "Editor/LevelEditor/ProfilerWindow.hpp"
#include "Editor/LevelEditor/SceneFiles.hpp"
#include "Editor/LevelEditor/SceneWorkspace.hpp"
#include "Editor/LevelEditor/ShotDirector.hpp"
#include "Editor/Core/ShotOptions.hpp"
#include "Editor/LevelEditor/ViewportCapture.hpp"
#include "Editor/LevelEditor/WindowTitles.hpp"
#include "Editor/Panels/Logs/LogsPanel.hpp"
#include "Editor/Panels/PropertyEditor/ComponentWidgetRegistry.hpp"
#include "Editor/Panels/PropertyEditor/ReflectedFieldText.hpp"
#include "Editor/Core/CommandHistory.hpp"

#include <Common/Core/Constants.hpp>
#include <Common/Core/NumberText.hpp>
#include <Common/Core/Profiler.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/Graphic/Denoise/OidnDenoiser.hpp>
#include <Engine/Graphic/DrawCounters.hpp>
#include <array>
#include <Engine/Graphic/GeometryPool.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Graphic/GpuDriven/DrawCommandCache.hpp>
#include <Engine/Core/CameraEntityView.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Graphic/DistanceField/DistanceFieldSceneData.hpp>
#include <Engine/Graphic/GlobalIllumination/SurfaceCacheRenderer.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/ECS/AtmosphereSunLight.hpp>
#include <Engine/ECS/System/SystemRules.hpp>
#include <Engine/ECS/System/PhysicsECSSystem.hpp>
#include <PhysicsCore/PhysicsWorld.hpp>
#include <Engine/Graphic/Neural/FusedMlpCompute.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/View/FrameDeterminism.hpp>
#include <Common/Settings/MachineSettings.hpp>
#include <Engine/Graphic/ViewBudgetGate.hpp>
#include <ImGui/imgui.h>
#include <ImGui/imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <charconv>
#include <cmath>
#include <glm/gtc/quaternion.hpp>
#include <Common/Json/Json.hpp>
#include <Engine/Core/Serialize/WorldPartitionRules.hpp>
#include <Engine/ECS/System/PhysicsBodyLifetime.hpp>
#include <format>
#include <string_view>
#include <utility>
#include <Engine/ECS/CameraComponent.hpp>
#include <Engine/ECS/DirectionLightComponent.hpp>
#include <Engine/ECS/PrefabComponent.hpp>
#include <Engine/ECS/TagComponent.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/ECS/UUIDComponent.hpp>
#include <Engine/World/Partition/AlwaysLoadedComponent.hpp>
#include <VFX/Public/VFXWorld.hpp>
#include <Common/Json/ReadWrite.hpp>
#include <Engine/Graphic/GpuDriven/CullPhaseCounts.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/ForwardPrepassStats.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/VirtualShadowMap.hpp>
#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracer.hpp>
#include <Engine/Graphic/Neural/NeuralRadianceCache.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>

namespace Desert::Editor
{
    namespace
    {
        // The census entries only the frame itself decides. THEIR OWNER IS THE LAST BUILT FRAME and their one
        // writer is its announcement (OnFramePresented's noteAfterFrame); SampleFrameQuiescence carries them over
        // into each fresh census unchanged and never writes them. A frame being built cannot know them, so the
        // window capture's expectation leaves them out (RecordWindowCaptureIfDue).
        // THE GUARANTEE: a raised entry keeps the census unsettled, so MeasureHoldsFrame is false and the next
        // frame IS built (off the count, clock held) - the only frame that can lower it. A census that erased them
        // before the frame read as settled, held every frame, and the entry raised again on each interface-only
        // present: the measure never settled after a camera cut (GRASS-CUT-SETTLE D1, D2).
        constexpr Control::PendingWork kDecidedByTheFrame[] = {
             Control::PendingWork::Displacement, Control::PendingWork::SubsurfaceHistory,
             Control::PendingWork::MaterialPipelines, Control::PendingWork::GrassInstances };

        // Subject::Entity — the entity named by its decimal UUID, in the open scene.
        // The entity a request names: its decimal UUID, or `selected` - the one selected entity, so a scripted
        // scenario can address what it just created without knowing the UUID the editor generated.
        Common::ResultStr<Common::UUID> ControlEntityId( const std::string& id )
        {
            if ( id == "selected" )
            {
                if ( Core::SelectionManager::Count() != 1 )
                    return Common::MakeError<Common::UUID>( std::format(
                         "'selected' names the one selected entity, and {} are selected",
                         Core::SelectionManager::Count() ) );
                return Common::MakeSuccess( Common::UUID( Core::SelectionManager::GetSelection().front() ) );
            }
            std::uint64_t value = 0;
            const char*   end   = id.data() + id.size();
            if ( const auto [at, ec] = std::from_chars( id.data(), end, value ); ec != std::errc{} || at != end )
                return Common::MakeError<Common::UUID>( std::format(
                     "'{}' is not an entity UUID (decimal, as 'properties' / the outliner give it) nor "
                     "'selected'",
                     id ) );
            return Common::MakeSuccess( Common::UUID( value ) );
        }

        Common::ResultStr<ECS::Entity> ControlEntity( ::Desert::Core::Scene& scene, const std::string& id )
        {
            const auto uuid = ControlEntityId( id );
            if ( !uuid )
                return Common::MakeError<ECS::Entity>( uuid.GetError() );
            const auto ref = scene.FindEntityByID( uuid.GetValue() );
            if ( !ref )
                return Common::MakeError<ECS::Entity>( std::format( "no entity {} in the open scene", id ) );
            return Common::MakeSuccess( ECS::Entity( ref->get() ) );
        }

        // Subject::Tool — the tool settings of the active editor mode; only Foliage carries them as rows
        // (Landscape's are palette entries, group 'Landscape'; Modeling's are subject 'modeling').
        Common::BoolResultStr ToolSubjectAvailable()
        {
            if ( Core::ViewportMode::IsFoliage() )
                return Common::MakeSuccess( true );
            return Common::MakeError<bool>(
                 "subject 'tool' is the active mode's tool settings and Foliage mode is not on; run 'Foliage "
                 "mode' first (Modeling's values are subject 'modeling', Landscape's are palette entries)" );
        }

        Common::Json::Object ReflectedRowsToJson( const std::string&                    subject,
                                                  const std::vector<ReflectedFieldRow>& rows )
        {
            Common::Json::Value::Array entries;
            for ( const ReflectedFieldRow& row : rows )
            {
                Common::Json::Object item;
                item["name"]  = Control::StateDetail::Str( row.Path );
                item["type"]  = Control::StateDetail::Str( row.Type );
                item["value"] = Control::StateDetail::Str( row.Text );
                entries.push_back( Common::Json::Value( item ) );
            }
            Common::Json::Object payload;
            payload["subject"]    = Control::StateDetail::Str( subject );
            payload["properties"] = Common::Json::Value( entries );
            return payload;
        }

        // THE WORLD'S PARTITION AS ROWS: the whole block as JSON, then each grid's fields by the grid's name.
        void AppendWorldPartitionRows( const ::Desert::Core::Scene& scene, std::vector<ReflectedFieldRow>& rows )
        {
            const auto& partition = scene.GetWorldPartition();
            if ( !partition )
                return;
            rows.push_back( { "WorldPartition", "json", Common::Json::Write( *partition ) } );
            // World Settings > World Partition's one field (WP23): 0 = absent, the world ships in the base archive.
            rows.push_back( { "WorldPartition.ChunkRegionSize", "float",
                              std::format( "{}", partition->ChunkRegionSize.value_or( 0.0f ) ) } );
            for ( const ::Desert::Core::RuntimePartitionSerialized& runtime : partition->RuntimePartitions )
            {
                const std::string at = "WorldPartition.RuntimePartitions." + runtime.Name + ".";
                rows.push_back( { at + "Name", "string", runtime.Name } );
                rows.push_back(
                     { at + "Type", "string",
                       std::string( ::Desert::Core::Rules::RuntimePartitionTypeName( runtime.Type ) ) } );
                if ( runtime.LHGrid.has_value() )
                {
                    rows.push_back( { at + "CellSize", "float", std::format( "{}", runtime.LHGrid->CellSize ) } );
                    rows.push_back(
                         { at + "LoadingRange", "float", std::format( "{}", runtime.LHGrid->LoadingRange ) } );
                    rows.push_back( { at + "Priority", "int", std::format( "{}", runtime.LHGrid->Priority ) } );
                }
                rows.push_back( { at + "HLODSetups", "json",
                                  runtime.HLODSetups.has_value() ? Common::Json::Write( *runtime.HLODSetups )
                                                                 : std::string( "[]" ) } );
            }
        }

        // `set world WorldPartition <json>` (the whole block) or `set world
        // WorldPartition.RuntimePartitions.<Name>.<Field> <text>`: the block after the edit, committed through the
        // panel's own EditWorldPartition (one undo step).
        Common::BoolResultStr SetWorldPartitionProperty( const std::shared_ptr<::Desert::Core::Scene>& scene,
                                                         const std::string& property, const std::string& text )
        {
            ::Desert::Core::WorldPartitionSerialized after;
            if ( property == "WorldPartition" )
            {
                auto parsed = Common::Json::Read<::Desert::Core::WorldPartitionSerialized>( text );
                if ( !parsed )
                    return Common::MakeError<bool>( "WorldPartition: " + parsed.GetError() );
                after = std::move( parsed.GetValue() );
            }
            else
            {
                constexpr std::string_view kGrids  = "WorldPartition.RuntimePartitions.";
                const auto&                current = scene->GetWorldPartition();
                if ( !current )
                    return Common::MakeError<bool>( std::string(
                         "the world is not partitioned; set 'WorldPartition' to the whole block first" ) );
                // `set world WorldPartition.DataLayers <json list>`: the world's data layers as a whole (UE's Data
                // Layer Outliner New / Delete / Initially Loaded in one edit); `[]` states none, so no key is written.
                if ( property == "WorldPartition.DataLayers" )
                {
                    auto parsed = Common::Json::Read<std::vector<::Desert::Core::DataLayerSerialized>>( text );
                    if ( !parsed )
                        return Common::MakeError<bool>( "WorldPartition.DataLayers: " + parsed.GetError() );
                    after            = *current;
                    after.DataLayers = parsed.GetValue().empty()
                                            ? std::nullopt
                                            : std::optional<std::vector<::Desert::Core::DataLayerSerialized>>(
                                                   std::move( parsed.GetValue() ) );
                    return EditWorldPartition( scene, std::format( "Set {}", property ), std::move( after ) );
                }
                // `set world WorldPartition.HLODLayers <json list>`: the world's HLOD layers as a whole (the panel's
                // HLOD layers section - New / Rename / Delete / Builder / Spatially Loaded / the builder's Settings -
                // in one edit); `[]` states none, so no key is written. Refused by the same Rules::ValidateHLODLayers
                // as the panel.
                if ( property == "WorldPartition.HLODLayers" )
                {
                    auto parsed = Common::Json::Read<std::vector<::Desert::Core::HLODLayerSerialized>>( text );
                    if ( !parsed )
                        return Common::MakeError<bool>( "WorldPartition.HLODLayers: " + parsed.GetError() );
                    after            = *current;
                    after.HLODLayers = parsed.GetValue().empty()
                                            ? std::nullopt
                                            : std::optional<std::vector<::Desert::Core::HLODLayerSerialized>>(
                                                   std::move( parsed.GetValue() ) );
                    return EditWorldPartition( scene, std::format( "Set {}", property ), std::move( after ) );
                }
                if ( property == "WorldPartition.ChunkRegionSize" )
                {
                    // The panel's DragFloat in text: centimetres, 0 clears it (the base archive), as the panel.
                    after = *current;
                    std::size_t                used = 0;
                    const std::optional<float> size = Common::FloatFromText( text, &used );
                    if ( !size || used != text.size() || !std::isfinite( *size ) || *size < 0.0f )
                        return Common::MakeError<bool>( std::format(
                             "'{}' is not a region size in cm (a finite number >= 0; 0 = the base archive)",
                             text ) );
                    after.ChunkRegionSize = *size > 0.0f ? std::optional<float>( *size ) : std::nullopt;
                    return EditWorldPartition( scene, std::format( "Set {}", property ), std::move( after ) );
                }
                const std::size_t dot = property.rfind( '.' );
                if ( !property.starts_with( kGrids ) || dot < kGrids.size() )
                    return Common::MakeError<bool>(
                         std::format( "'{}' is not WorldPartition, WorldPartition.ChunkRegionSize, "
                                      "WorldPartition.DataLayers, WorldPartition.HLODLayers or "
                                      "WorldPartition.RuntimePartitions.<Name>.<Field>",
                                      property ) );
                const std::string name  = property.substr( kGrids.size(), dot - kGrids.size() );
                const std::string field = property.substr( dot + 1 );
                after                   = *current;
                const auto index = ::Desert::Core::Rules::GridIndexOf( after, std::optional<std::string>( name ) );
                if ( !index )
                    return Common::MakeError<bool>(
                         std::format( "the world states no runtime partition '{}'", name ) );
                ::Desert::Core::RuntimePartitionSerialized& runtime = after.RuntimePartitions[*index];
                // The LHGrid's own numbers exist on an LHGrid partition only (RuntimePartitionSerialized::LHGrid).
                const bool gridField = field == "CellSize" || field == "LoadingRange" || field == "Priority";
                if ( gridField && !runtime.LHGrid.has_value() )
                    return Common::MakeError<bool>( std::format(
                         "partition '{}' is not an LHGrid partition; it has no {}", runtime.Name, field ) );
                if ( field == "Name" )
                    runtime.Name = text;
                else if ( field == "Type" )
                {
                    // A type change carries its settings block with it: an LHGrid gains the main grid's
                    // defaults, any other type states none - never a block its type does not read.
                    if ( text == "LHGrid" )
                    {
                        runtime.Type = ::Desert::Core::RuntimePartitionType::LHGrid;
                        if ( !runtime.LHGrid.has_value() )
                            runtime.LHGrid.emplace();
                    }
                    else if ( text == "Persistent" )
                    {
                        runtime.Type = ::Desert::Core::RuntimePartitionType::Persistent;
                        runtime.LHGrid.reset();
                        runtime.HLODSetups.reset();
                    }
                    else
                        return Common::MakeError<bool>(
                             std::format( "'{}' is not a partition type; LHGrid or Persistent", text ) );
                }
                else if ( field == "HLODSetups" )
                {
                    auto parsed =
                         Common::Json::Read<std::vector<::Desert::Core::RuntimePartitionHLODSetupSerialized>>(
                              text );
                    if ( !parsed )
                        return Common::MakeError<bool>( std::format( "{}: {}", property, parsed.GetError() ) );
                    if ( parsed.GetValue().empty() )
                        runtime.HLODSetups.reset(); // none is stated as no key, never as an empty list
                    else
                        runtime.HLODSetups = std::move( parsed.GetValue() );
                }
                else if ( field == "CellSize" || field == "LoadingRange" )
                {
                    ::Desert::Core::RuntimePartitionLHGridSerialized& grid  = *runtime.LHGrid;
                    std::size_t                used  = 0;
                    const std::optional<float> value = Common::FloatFromText( text, &used );
                    if ( !value || used != text.size() )
                        return Common::MakeError<bool>(
                             std::format( "'{}' is not a value for {}", text, property ) );
                    if ( field == "CellSize" )
                        grid.CellSize = *value;
                    else
                        grid.LoadingRange = *value;
                }
                else if ( field == "Priority" )
                {
                    int        priority = 0;
                    const auto read     = std::from_chars( text.data(), text.data() + text.size(), priority );
                    if ( read.ec != std::errc{} || read.ptr != text.data() + text.size() )
                        return Common::MakeError<bool>(
                             std::format( "'{}' is not a value for {}", text, property ) );
                    runtime.LHGrid->Priority = priority;
                }
                else
                    return Common::MakeError<bool>( std::format(
                         "a runtime partition's fields are Name, Type, CellSize, LoadingRange, Priority, "
                         "HLODSetups; not '{}'",
                         field ) );
            }
            return EditWorldPartition( scene, std::format( "Set {}", property ), std::move( after ) );
        }

        // ── THE VIEWPORT IN PLAY IS THE PLAYER'S VIEW TARGET ──────────────────────────────────────────
        //
        // In Play the viewport looks through the camera entity ResolveViewTarget chose (UE: the player
        // controller's view target), driven into a GameplayCamera from that entity's WORLD transform every
        // frame (Scene::UpdateActiveCameraSource). Moving "the viewport camera" there means moving that
        // entity - the same write the Pilot mode makes (CameraPilot.cpp), world pose -> local transform
        // under the parent chain - so the next frame's view is the pose asked for. Writing the
        // GameplayCamera itself would be overwritten from the entity one frame later: the defect this
        // replaces answered success and left the view where it was. Play's edits are discarded at Stop with
        // the rest of the played world, so no undo step is recorded.
        [[nodiscard]] Common::BoolResultStr WritePlayViewCamera( ::Desert::Core::Scene&    scene,
                                                                 const ViewportCameraWrite which,
                                                                 const std::vector<float>& value )
        {
            const entt::entity target   = scene.GetViewTarget();
            auto&              registry = scene.GetRegistry();
            if ( target == entt::null || !registry.valid( target ) ||
                 !registry.has<ECS::CameraComponent, ECS::TransformComponent>( target ) )
                return Common::MakeError<bool>(
                     "the scene is in Play and the view is not a camera entity, so there is no camera to move. "
                     "Leave Play ('Action' / 'Stop') and place the editor camera instead." );

            ECS::Entity entity( target, registry );
            auto&       lens = entity.GetComponent<ECS::CameraComponent>().Data;
            if ( which == ViewportCameraWrite::FOV )
            {
                lens.FOV = value[0];
                return Common::MakeSuccess( true );
            }

            const auto&     tc    = entity.GetComponent<ECS::TransformComponent>();
            const glm::mat4 world = entity.GetWorldTransform();
            const auto      now   = ::Desert::Core::CameraEntityViewOf( world, lens.FOV, lens.Near, lens.Far );

            const glm::vec3           position = ( which == ViewportCameraWrite::Position )
                                                      ? glm::vec3( value[0], value[1], value[2] )
                                                      : now.Position;
            ::Desert::Core::ViewBasis basis    = now.Basis;
            if ( which == ViewportCameraWrite::Direction )
            {
                // A named direction is an upright one, as SnapToDirection makes it for the editor camera;
                // straight up or down has no upright, and there the view's top is world -Z (UE's Top view).
                basis.Forward = glm::normalize( glm::vec3( value[0], value[1], value[2] ) );
                basis.Up      = ( std::abs( basis.Forward.y ) > 0.9999f ) ? glm::vec3( 0.0f, 0.0f, -1.0f )
                                                                          : glm::vec3( 0.0f, 1.0f, 0.0f );
            }

            const glm::mat4 parentWorld = world * glm::inverse( tc.GetTransform() );
            const glm::vec3 worldScale( glm::length( glm::vec3( world[0] ) ), glm::length( glm::vec3( world[1] ) ),
                                        glm::length( glm::vec3( world[2] ) ) );
            const glm::mat4 local = glm::inverse( parentWorld ) *
                                    ::Desert::Core::CameraWorldTransformFor( position, basis, worldScale );
            const glm::mat3 rotation( glm::normalize( glm::vec3( local[0] ) ),
                                      glm::normalize( glm::vec3( local[1] ) ),
                                      glm::normalize( glm::vec3( local[2] ) ) );
            ECS::LocalTransform posed = tc.GetLocal();
            posed.Translation         = glm::vec3( local[3] );
            posed.Rotation            = glm::eulerAngles( glm::quat_cast( rotation ) );
            entity.SetLocalTransform( posed );
            return Common::MakeSuccess( true );
        }
    } // namespace
    // =============================================================================================
    // THE CONTROL CHANNEL
    //
    // Four functions and one promise. The promise is that a reply leaves only after a frame that already
    // reflects the command it answers — see Editor/Core/Control/ControlPipeline.hpp for why that is not
    // the same as "the next frame", and what it took to make it true rather than usually true.
    //
    // The order around one frame is:
    //   OnUpdate      ServiceControlChannel()   read a request, run it, arm the gate
    //   OnUpdate      ...deferred queues drain, the scene renders...
    //   OnUpdate      SampleFrameQuiescence()   what was still outstanding while this frame was made
    //   OnUIRender    RecordWindowCaptureIfDue()  the interface's draw, then (when due) the copy, are enqueued
    //   render task   interface graph (acquires the back buffer), the copy, submit, present
    //   OnFramePresented                        judge the frame; take the shot; release the reply
    // =============================================================================================

    namespace
    {
        // MEM-BUDGET2 D1/D3: the ONE allocator walk of a `frames` step, split by owner (MemoryOwnerOf), closing the
        // memory window the step's counted frames sampled. A failed walk ends the window with no split and says
        // why: the dump then prints that no window closed, never rows of zeros.
        void CloseMemoryWindow()
        {
            const Common::ResultStr<std::array<uint64_t, Graphic::kMemoryOwnerCount>> owners =
                 Graphic::ReadAllocatorOwners();
            if ( !owners.IsSuccess() )
            {
                LOG_ERROR( "[Control] memory window not closed: {}", owners.GetError() );
                Graphic::MemoryWatch::DiscardWindow();
                return;
            }
            Graphic::MemoryWatch::CloseWindow( owners.GetValue() );
        }
    } // namespace

    void ControlService::ServiceChannel()
    {
        // THE MEMORY WINDOW CLOSES FIRST (MEM-BUDGET2 D1), on the update after a `frames` step's last counted frame:
        // that frame's transients are still placed (nothing uncounted was built since), its sample is in the window
        // (Renderer::WaitFrameSlot ran before this update), and the walk's milliseconds land on no counted frame's
        // capture - the profiler closes the capture on this frame's BeginFrame. Before every request, so a dump read
        // on this update sees the closed window.
        if ( m_MemoryWindowClosing )
        {
            m_MemoryWindowClosing = false;
            CloseMemoryWindow();
        }
        // THE CHANNEL'S CLOCK ADVANCES WHEN AN UPDATE BEGINS TO BUILD A FRAME, NOT WHEN ONE IS PRESENTED
        // (FRAME-SLOT-1): m_FrameIndex is the serial of the frame this update builds, read by every arm below
        // and carried by that frame's presented notification (EditorLayer::CaptureFramePresented). In today's loop
        // each update presents its own frame before the next begins, so the serials are the ones the old
        // present-side increment gave; a present that lags its update can no longer release a reply armed
        // after its frame was built (the lagged view FPS-FIELD-BARN-PITCH p7_stop checks).
        if ( m_FrameBuildBegun )
            ++m_FrameIndex;
        m_FrameBuildBegun = true;
        m_FrameCounted    = false;
        m_FrameAdvances   = false;
        if ( !m_ControlSocket.IsListening() )
            return;

        // WQH p2: the command index `run` slices by (CommandRegistry::BuildGroup) is learnt from one full Build,
        // taken once, on the first frame the editor has settled - the boot's cost, never a scenario step's.
        if ( !m_CommandIndexLearnt && m_FrameQuiescence.Settled() )
        {
            m_CommandIndexLearnt = true;
            const auto                  start = std::chrono::steady_clock::now();
            std::vector<PaletteCommand> dictionary;
            m_Commands.Build( dictionary );
            LOG_INFO( "[Control] command index learnt from the whole dictionary ({} command(s)) in {:.1f} ms; a `run` "
                      "builds only its group's providers from here on",
                      dictionary.size(),
                      std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count() );
        }

        ServiceRequest();
        // ONE RULE FOR THE PREVIEW CLOCK AND THE CAMERA DRIVE (UE Movie Render Queue evaluates its camera per
        // rendered frame): both move only on a counted frame - inside `frames N`, read after this frame's request
        // - so `frames N` is exactly N steps of the camera and of the world's clock (DrivenPreviewCounting)
        // whatever the runner's poll cost between steps. An idle frame between two requests moves neither: a
        // camera that stepped on them gave two plays of one pan different frames (GRASS-T0 D1). Inside a frame
        // burst the two advance once per pose (Common::FrameBurst::AdvancesOn) and hold through the warm-up; a
        // Play the channel drives takes its fixed step on the same frames, and outside Play every frame of the
        // burst, warm-up included, is one fixed step of the frame's timestep (DrivenFrameSeconds).
        m_FrameCounted  = m_FramesUntil.has_value();
        m_FrameAdvances = m_FrameCounted;
        if ( m_Burst && m_FrameCounted )
            if ( const std::optional<uint32_t> frame = BurstFrameOf( m_FrameIndex ) )
            {
                m_FrameAdvances = m_Burst->Burst.AdvancesOn( *frame );
                // The pre-exposure follows the adapted luminance one frames-in-flight read-back later
                // (SceneRenderer: ScenePreExposure's source).
                if ( m_Burst->Burst.SettlesExposureOn( *frame, EngineContext::GetInstance().GetMaxFramesInFlight() ) )
                    SettleBurstExposure();
            }
        // Only the editor camera is driven from here; in Play the pose is the world's step (DrivenFrameSeconds).
        if ( m_FrameAdvances )
            if ( ::Desert::Core::EditorCamera* camera = m_Workspace.ActiveEditorCamera() )
                m_CameraDrive.Step( *camera );
        if ( !m_Measure )
            return;
        // An uncounted frame of an editor still settling (streaming, compiling) is built off the count with the
        // clock held, so the wait a shot needs can end; said once per stretch, with what it waits for. An
        // unsettled census never holds the frame (MeasureHoldsFrame), but this count reads the census of the
        // update before, while the hold reads the one sampled during this update: the stretch's last update may
        // find the fresh census settled and be held. So the N of "settled after N" is the number of uncounted
        // frames built, or that number plus one.
        const bool settling = !m_FrameCounted && !m_FrameQuiescence.Settled();
        if ( settling && !m_MeasureSettling )
            LOG_INFO( "[Control] measure: the editor is not settled ({}); uncounted frames render with the clock "
                      "held until it is.",
                      m_FrameQuiescence.Describe() );
        if ( settling )
            ++m_MeasureSettlingFrames;
        else if ( m_MeasureSettling )
            LOG_INFO( "[Control] measure: settled after {} uncounted frame(s) rendered (a history two runs may not "
                      "share).",
                      m_MeasureSettlingFrames );
        if ( !settling )
            m_MeasureSettlingFrames = 0;
        m_MeasureSettling = settling;
    }

    std::optional<uint32_t> ControlService::BurstFrameOf( const uint64_t serial ) const
    {
        if ( !m_Burst || serial < m_Burst->FirstSerial )
            return std::nullopt;
        const uint64_t frame = serial - m_Burst->FirstSerial;
        if ( frame >= m_Burst->Burst.TotalFrames() )
            return std::nullopt;
        return static_cast<uint32_t>( frame );
    }

    bool ControlService::BurstWritesFrame( const uint64_t serial ) const
    {
        const std::optional<uint32_t> frame = BurstFrameOf( serial );
        return frame && m_Burst->Burst.WritesOn( *frame );
    }

    void ControlService::WriteBurstImage( const BuiltFrame& built )
    {
        if ( !BurstWritesFrame( built.Serial ) || !m_Burst->Error.empty() )
            return;
        // The pose's last frame, its own copy, written after its own fence (WriteFrameCopyPng) - the frames after
        // it keep rendering meanwhile, as `shot.viewport` does.
        const uint32_t    frame = *BurstFrameOf( built.Serial );
        const uint32_t    pose  = static_cast<uint32_t>( m_Burst->Burst.PoseOfFrame( frame ) );
        const std::string path  = m_Burst->Burst.ImagePath( pose );
        if ( m_Capture.WriteViewportPng( path, built.ViewportCopy.get() ) )
            ++m_Burst->Written;
        else
            m_Burst->Error = std::format(
                 "image {} of the series ('{}') could not be written; the log has the reason.", pose, path );
    }

    Control::Response ControlService::FinishBurst( const Control::Response& reply )
    {
        const RunningBurst burst = std::move( *m_Burst );
        m_Burst.reset();
        if ( !reply.Ok() )
            return reply;
        if ( !burst.Error.empty() )
            return Control::Response::Failure( reply.Id(), burst.Error );
        // A series is the views of the one scene CutBurstViews cut: Play entered or left on the way swaps the
        // active scene, and images of two scenes, the second never cut, are no series.
        const auto& activeScene = m_Workspace.ActiveScene();
        if ( burst.CutScene.expired() || burst.CutScene.lock() != activeScene )
            return Control::Response::Failure(
                 reply.Id(), std::format( "the series '{}' changed scene before its last pose (Play entered or "
                                          "left); its images are not one view's consecutive poses.",
                                          burst.Burst.Series ) );
        if ( burst.Written != burst.Burst.Poses )
            return Control::Response::Failure(
                 reply.Id(),
                 std::format( "the series '{}' ended with {} of its {} images written; the log has the "
                              "frames that had no copy.",
                              burst.Burst.Series, burst.Written, burst.Burst.Poses ) );
        // In a Play the channel drives every pose is ONE fixed step of the world (DrivenFrameSeconds), and the
        // world's clock counts the steps it took. A step the scene held back (SceneWorkspace: Play's time stops
        // while streaming waits for the cell under the camera) leaves two images of one pose, and a frozen series
        // reads calm in every flicker metric: refused, never handed over as consecutive steps. Outside Play there
        // is no world clock to check: every frame of the burst took the fixed step and the preview clock counts
        // poses.
        if ( burst.PlayClockAtStart )
        {
            const double step  = static_cast<double>( ShotOptions::PlayStepSeconds );
            const double asked = static_cast<double>( burst.Burst.Poses ) * step;
            const auto   now   = PlaySimulatedSeconds();
            if ( !now )
                return Control::Response::Failure(
                     reply.Id(), std::format( "the series '{}' began in Play and Play ended before its last pose; its "
                                              "images are not {} consecutive steps of the world.",
                                              burst.Burst.Series, burst.Burst.Poses ) );
            const double moved = *now - *burst.PlayClockAtStart;
            if ( moved < asked - 0.5 * step || moved > asked + 0.5 * step )
                return Control::Response::Failure(
                     reply.Id(),
                     std::format( "the series '{}' moved Play's clock by {:.4f} s where its {} poses step {:.4f} s: a "
                                  "step was held (streaming waits for the cell under the camera) or taken twice; "
                                  "its images are not consecutive steps of the world.",
                                  burst.Burst.Series, moved, burst.Burst.Poses, asked ) );
        }
        rfl::Generic::Object payload;
        payload["series"] = rfl::Generic( burst.Burst.Series );
        payload["images"] = rfl::Generic( static_cast<int64_t>( burst.Written ) );
        return Control::Response::Success( reply.Id(), std::move( payload ) );
    }

    namespace
    {
        // The refusal of whatever addresses the active scene's views when there is no scene.
        constexpr std::string_view NoSceneReason = "there is no scene, so there is no view to address.";

        // THE ONE WALK OVER THE ACTIVE SCENE'S VIEWS: the renderer of every view whose camera @p feeds accepts.
        template <typename Feeds, typename Apply>
        void ForEachViewRenderer( SceneWorkspace& workspace, Feeds&& feeds, Apply&& apply )
        {
            if ( const auto& scene = workspace.ActiveScene() )
                for ( size_t view = 0; view < scene->GetViewCount(); ++view )
                    if ( feeds( scene->GetViewCamera( view ).get() ) )
                        if ( auto* renderer = scene->GetViewRenderer( view ) )
                            apply( *renderer );
        }

        // Every view of the active scene, whatever camera feeds it: a frame burst's views, in the editor and
        // in Play alike (CutBurstViews, SettleBurstExposure).
        template <typename Apply>
        void ForEachRenderer( SceneWorkspace& workspace, Apply&& apply )
        {
            ForEachViewRenderer(
                 workspace, []( const ::Desert::Core::Camera* ) { return true; }, std::forward<Apply>( apply ) );
        }

        // Only the views @p camera feeds: a placed pose of the editor camera (CutViewsOf).
        template <typename Apply>
        void ForEachRendererOf( SceneWorkspace& workspace, const ::Desert::Core::EditorCamera& camera,
                                Apply&& apply )
        {
            ForEachViewRenderer(
                 workspace, [&camera]( const ::Desert::Core::Camera* viewCamera )
                 { return viewCamera == &camera; }, std::forward<Apply>( apply ) );
        }
    } // namespace

    ControlService::StreamingBlock::StreamingBlock( Runtime::TextureService& textures, uint32_t& holders )
        : m_Textures( &textures ), m_Holders( &holders )
    {
        if ( ( *m_Holders )++ == 0 )
            m_Textures->SetStreamingBlocking( true );
    }

    ControlService::StreamingBlock::StreamingBlock( StreamingBlock&& other ) noexcept
        : m_Textures( std::exchange( other.m_Textures, nullptr ) ), m_Holders( std::exchange( other.m_Holders, nullptr ) )
    {
    }

    ControlService::StreamingBlock::~StreamingBlock()
    {
        if ( m_Textures != nullptr && --( *m_Holders ) == 0 )
            m_Textures->SetStreamingBlocking( false );
    }

    void ControlService::CutViewsOf( const ::Desert::Core::EditorCamera& camera )
    {
        // A PLACED POSE IS A TELEPORT, so it is a camera cut for every view this camera feeds (UE
        // FEditorViewportClient::SetIsCameraCut -> FSceneView::bCameraCut, as a bookmark jump makes it): the
        // histories reprojected from the old pose are reset. Without it the temporal history of the pose before
        // (a far view seconds away) was reprojected into the new one and settled over seconds as a pale block with
        // a straight edge (GRASS-SETTLE p21). A camera a person flies is never cut.
        ForEachRendererOf( m_Workspace, camera, []( auto& renderer ) { renderer.ResetTemporalHistory(); } );
    }

    void ControlService::CutBurstViews()
    {
        // A FRAME BURST STARTS: every view of the active scene is cut as a placed pose cuts its views. The series
        // belongs to the scene's views, not to the editor camera, so a Play view (the pawn's camera entity) is
        // cut the same way (GRASS-SPARKLE D2: a burst in Play was refused for want of an editor camera).
        ForEachRenderer( m_Workspace, []( auto& renderer ) { renderer.ResetTemporalHistory(); } );
    }

    void ControlService::SettleBurstExposure()
    {
        // A FRAME BURST'S WARM-UP ENDS (Common::FrameBurst::SettlesExposureOn): every view of the active scene
        // lands its eye adaptation on what this frame measures, as CutBurstViews finds them; nothing else resets.
        ForEachRenderer( m_Workspace, []( auto& renderer ) { renderer.SettleExposure(); } );
    }

    void ControlService::ServiceRequest()
    {
        // A held nn-check reply goes out the frame its graph completed in; until then nothing else is read.
        if ( ServiceNnCheck() )
            return;
        // A window shot's reply goes out once its worker has written the file; until then nothing else is read.
        if ( ServiceShotWrite() )
            return;

        // A request whose reply has not gone out yet holds the channel. Reading a second one here would
        // hand the ordering guarantee to whoever wrote the client: two commands in flight cannot both be
        // "the command the next settled frame proves".
        if ( m_ControlInFlight )
        {
            // THE CONNECTION IS STILL SERVICED, THE SOCKET IS JUST NOT READ FROM. A second request must
            // not be taken while one is in flight — that is the whole of the ordering guarantee — but a
            // readiness wait can last a whole boot, and a peer that has GONE is only ever detected by
            // reading from it. Without this the editor would hold the channel open for a client that is no
            // longer there and refuse every new one until the wait ended by itself.
            m_ControlSocket.ServiceConnection();
            if ( AbandonControlRequestIfItsAskerIsGone() )
                return;

            // ONE STATE MEANS ONE THING: a request in flight with an IDLE gate is a request the readiness
            // wait has just released and that has not run yet. Every other combination clears itself in
            // OnFramePresented, so this is the only way to be here. Running it at the top of OnUpdate and
            // not at the point of release keeps ONE execution site for control commands — the same point
            // in the frame a request that never had to wait is run at.
            if ( m_ControlGate.IsArmed() || m_ControlPendingReply )
                return;

            const Control::Request held = *m_ControlInFlight;
            m_ControlInFlight.reset();
            RunControlRequest( held );
            return;
        }

        const std::optional<std::string> line = m_ControlSocket.PollRequestLine();
        if ( !line )
            return;

        const auto parsed = Control::ParseRequest( *line );
        if ( !parsed )
        {
            // Answered immediately: a request that did not parse has no id to echo and nothing to wait
            // for. Silence here would be indistinguishable from an editor that had stopped reading.
            m_ControlSocket.SendResponseLine(
                 Control::FormatResponse( Control::Response::Failure( 0, parsed.GetError() ) ) );
            return;
        }

        const Control::Request& request = parsed.GetValue();

        // AN EDITOR THAT HAS NOT READ THE PROJECT DOES NOT ANSWER ABOUT IT.
        //
        // This is the whole of A6-1's second half, and it is one branch because the mechanism it needs
        // already existed: PendingWork::StartupLoading has been in the quiescence census since the channel
        // landed, and the gate has always been able to hold something until a presented frame proves the
        // census empty. What was missing is that the READS never asked. `commands` was answered from the
        // asset cache the moment it arrived, and the cache is filled by five separate startup stages — so
        // for 3.3 s of every boot the palette successfully offers 106 of this project's 130 openable
        // assets, and for the seconds before that, none of them. Neither answer says which it is.
        //
        // Held, not refused, because a refusal only moves the problem: the client would have to guess how
        // long to wait and ask again, which is the polling loop this channel exists to delete. The refusal
        // still exists — it is what a gate timeout produces, and it names what never finished.
        //
        // WHICH operations need this is the protocol's decision, not this file's: `state` and `quit` are
        // exempt, for reasons written where the table is (Control/ControlProtocol.hpp). ControlService.cpp is
        // compiled by no test suite, so a rule stated here is a rule nothing can show going red.
        if ( Control::NeedsReadyEditor( request.Operation ) && !m_FrameQuiescence.Settled() )
        {
            LOG_INFO( "[Control] request {} is waiting for the editor to finish coming up: {}.", request.Id,
                      m_FrameQuiescence.Describe() );
            m_ControlInFlight       = request;
            m_ControlInFlightClient = m_ControlSocket.ClientGeneration();
            m_ControlGate.ArmForReadiness( m_FrameIndex, Control::FrameGate::Clock::now() );
            return;
        }

        RunControlRequest( request );
    }

    // Execute one request and decide whether its reply leaves now or waits for the frame that proves it.
    //
    // Split out of ServiceControlChannel because there are now two ways to ARRIVE at a request — read from
    // the socket, or released by the readiness gate a few frames later — and exactly one way to RUN one.
    // Two execution sites for one thing is the shape this codebase spends its days removing.
    void ControlService::RunControlRequest( const Control::Request& request )
    {
        // nn-check is answered when the frame its graph was recorded into has completed on the GPU, not by a
        // presented frame: its reply is held by ServiceNnCheck, a refusal goes out now.
        if ( request.Operation == Control::Op::NnCheck )
        {
            if ( const std::optional<Control::Response> refused = SubmitNnCheck( request.Id ) )
                m_ControlSocket.SendResponseLine( Control::FormatResponse( *refused ) );
            return;
        }

        Control::Response response = ExecuteControlRequest( request );

        // READS ANSWER NOW; ANYTHING THAT CAN CHANGE THE PICTURE WAITS FOR ONE.
        //
        // `commands`, `properties` and `state` observe and change nothing, so making them wait for a
        // FURTHER frame would buy latency and no guarantee at all. `run`, `set` and the two shots are the
        // ones the promise is about — and a shot does not merely wait for the settled frame, it IS taken
        // on it, which is why its response is finished in OnFramePresented rather than here.
        //
        // NOT TO BE CONFUSED WITH THE READINESS WAIT ABOVE, which the reads DO take part in. The two are
        // different questions about different moments: "has the editor finished coming up, so that this
        // answer is about the real project?" is asked BEFORE a request runs, of every operation but the
        // two exemptions; "has a frame been presented that shows what this command did?" is asked AFTER,
        // and only of the commands that did something. By the time execution reaches this line the editor
        // is settled either way, so a read answers from a state it has actually finished building.
        //
        // `set` is in the list for exactly the reason `run` is: it moves the preview, and a client that
        // set a value and captured immediately would photograph the frame BEFORE it. That failure is the
        // whole subject of the sequence this document exists to prove.
        const bool waitsForAFrame =
             response.Ok() &&
             ( request.Operation == Control::Op::Run || request.Operation == Control::Op::Set ||
               request.Operation == Control::Op::Drag || request.Operation == Control::Op::Advance ||
               request.Operation == Control::Op::Measure || request.Operation == Control::Op::Frames ||
               request.Operation == Control::Op::Input ||
               Control::IsShot( request.Operation ) );

        if ( !waitsForAFrame )
        {
            m_ControlSocket.SendResponseLine( Control::FormatResponse( response ) );
            if ( request.Operation == Control::Op::Quit && response.Ok() )
                m_ControlQuitCode = request.ExitCode;
            return;
        }

        HoldForEffect( request, std::move( response ) );
    }

    /**
     * @brief Is the connection that asked still the connection on the other end? Abandon the request if
     *        not, and say whether it did.
     *
     * A REPLY MUST REACH THE CLIENT THAT ASKED FOR IT, and "somebody is connected" does not say that.
     * Measured while building the readiness wait: client A parked a `commands` during the boot and was
     * killed; the editor noticed the loss and, in the SAME service call, accepted client B into the freed
     * slot — the accept loop runs immediately after the read that detects a disconnect. HasClient() was
     * true again, the parked request went on, and A's answer of 311 commands was written to B's socket.
     * B had also sent id 1, so the reply was indistinguishable from its own at both ends.
     *
     * The generation is what makes the question answerable. Nothing is sent to the vanished client — there
     * is nobody to tell — and nothing is sent to its successor either, which is the whole point.
     */
    bool ControlService::AbandonControlRequestIfItsAskerIsGone()
    {
        if ( !m_ControlInFlight )
            return false;
        if ( m_ControlSocket.HasClient() && m_ControlSocket.ClientGeneration() == m_ControlInFlightClient )
            return false;

        LOG_INFO( "[Control] the client that asked for request {} is gone (generation {} -> {}); abandoning "
                  "it unanswered rather than replying to whoever holds the channel now.",
                  m_ControlInFlight->Id, m_ControlInFlightClient, m_ControlSocket.ClientGeneration() );

        m_ControlGate.Disarm();
        m_ControlInFlight.reset();
        m_ControlPendingReply.reset();
        m_ControlInFlightClient = 0;
        m_Burst.reset();
        return true;
    }

    std::optional<float> ControlService::DrivenFrameSeconds() const
    {
        if ( !m_ControlSocket.IsListening() )
            return std::nullopt;
        if ( m_Play.InPlayMode() )
        {
            if ( !PlaySimulatedSeconds() )
                return std::nullopt;
            // A frame burst steps Play on the frames it steps the camera drive on - ServiceChannel's one verdict,
            // a pose's first frame (Common::FrameBurst::AdvancesOn) - so a burst's images are consecutive steps of
            // the world. FinishBurst refuses the series whose steps the world did not take.
            return ( m_AdvanceUntil || ( m_Burst && m_FrameAdvances ) ) ? ShotOptions::PlayStepSeconds : 0.0f;
        }
        // Outside Play the world's clock is the preview clock (DrivenPreviewCounting), but the frame's step still
        // drives what integrates time above it - the auto exposure adapts by it (SceneRenderer, AEAverage). Every
        // frame of a frame burst, warm-up included, takes the one fixed step, so the exposure path of a replay is
        // a function of its frames and never of the wall clock: two plays of one burst took two paths and stored
        // two pictures (GRASS-FLICKER-RESIDUE D5). Without a burst the caller keeps its own step.
        if ( m_Burst )
            return ShotOptions::PlayStepSeconds;
        return std::nullopt;
    }

    std::optional<bool> ControlService::DrivenPreviewCounting() const
    {
        if ( !m_ControlSocket.IsListening() || m_Play.InPlayMode() )
            return std::nullopt;
        // The frame's own verdict, taken in ServiceChannel before SampleFrameQuiescence may end the wait: the last
        // counted frame steps the clock too, so `frames N` is N steps; the camera drive steps on the same frames.
        return m_FrameAdvances;
    }

    bool ControlService::MeasureHoldsFrame() const
    {
        // Held only on a settled census, and the census carries the last built frame's own verdict on the entries
        // it decides (kDecidedByTheFrame): a frame that left any of them raised is followed by a built frame.
        return m_Measure && !m_FrameCounted && DrivenPreviewCounting().has_value() && m_FrameQuiescence.Settled();
    }

    bool ControlService::WantsLinearCapture() const
    {
        if ( !m_ControlSocket.IsListening() )
            return false;
        return m_Measure || ( m_ControlInFlight && m_ControlInFlight->Operation == Control::Op::ShotViewport &&
                              m_ControlInFlight->Hdr );
    }

    std::optional<double> ControlService::PlaySimulatedSeconds() const
    {
        return m_Play.SimulatedSeconds();
    }

    bool ControlService::PlayWaitsBehindOverlay() const
    {
        return m_Play.WaitsBehindStreaming();
    }

    void ControlService::SampleFrameQuiescence( const bool startupLoading, const bool reflectionCapturesFilling,
                                                const bool                       texturesStreaming,
                                                const Control::BackgroundReport& hlodBuild,
                                                const Control::BackgroundReport& liveCoding,
                                                const bool miniMapBuildRunning, const bool meshDropsLoading,
                                                const bool editorHLODsReading,
                                                const bool modelingPreviewOutstanding )
    {
        Control::EditorQuiescence quiescence;
        // CONTENT SETTLING COUNTS AS STARTUP LOADING FOR THE CHANNEL, and it has to: the channel's whole
        // contract is that a reply is released only after a presented frame on whose entry no deferred
        // work from that command remained. A `shot.viewport` answered while a worker is still reading the
        // sky would hand back a picture of a scene without its clouds and call it the scene.
        quiescence.Set( Control::PendingWork::StartupLoading, startupLoading );
        // UE's tool Accept is disabled until the background compute has a valid result (HaveValidResult); here
        // Accept stays raised until it lands (MeshProcessingTool::Update), and the reply to it waits with it.
        {
            const Core::ModelingState& modeling = Core::ModelingState::Get();
            quiescence.Set( Control::PendingWork::ModelingAccept,
                            modeling.ReqAccept && modeling.ActiveTool != Core::ModelingState::Tool::None );
        }
        // UE UMeshOpPreviewWithBackgroundCompute: the preview is valid only once its compute has landed. Sampled
        // before the viewport pass, so a tool opened or a setting changed by this frame's command already counts.
        quiescence.Set( Control::PendingWork::ModelingPreview, modelingPreviewOutstanding );
        quiescence.Set( Control::PendingWork::SceneLoad, m_SceneFiles.HasPendingLoad() );
        quiescence.Set( Control::PendingWork::NewScene, m_SceneFiles.HasPendingNew() );
        // THE GRID BELONGS HERE TOO, and the pending DOCK is part of it: the layout is applied a frame
        // after the views open, so a reply released between the two would hand back a screenshot of four
        // floating windows and call it the grid.
        quiescence.Set( Control::PendingWork::SceneView, m_Workspace.HasPendingRequests() );
        quiescence.Set( Control::PendingWork::SceneStop, m_Play.HasPendingRequests() );
        quiescence.Set( Control::PendingWork::DocumentCloses, m_Documents.HasPendingCloses() );
        // The queue is a file-static inbox drained by ServiceSubjectOpenRequests, so "is anything queued"
        // is asked of the queue itself rather than of a copy this layer keeps — a copy would be a second
        // answer, and the two would disagree on exactly the frame an open was handled halfway.
        quiescence.Set( Control::PendingWork::AssetOpens,
                        Core::SubjectOpenRequests::HasPending() || Core::AssetFieldRequests::HasPending() );
        quiescence.Set( Control::PendingWork::OpenRefusal, m_Documents.HasPendingRefusal() );
        // Asked of the request itself, for SubjectOpenRequests' reason above. It stays pending for one
        // frame AFTER it is performed, because the frame that performs a nudge is not the frame that
        // draws it -- see Editor/Core/ControlNudgeRequest.hpp.
        quiescence.Set( Control::PendingWork::ControlNudge, Core::ControlNudgeRequests::HasPending() );
        quiescence.Set( Control::PendingWork::PointerDrag,
                        Control::PointerInjection::Playing() || Control::InputInjection::Playing() );
        // Asked of the clock the world moves by, not of frames or wall time: physics banks real time and caps
        // its steps per frame, so only its own count says how far the fall has gone. Leaving Play ends the wait.
        if ( m_AdvanceUntil )
        {
            const auto now = PlaySimulatedSeconds();
            if ( !now || *now >= *m_AdvanceUntil )
                m_AdvanceUntil.reset();
        }
        quiescence.Set( Control::PendingWork::GameTime, m_AdvanceUntil.has_value() );
        // Frames are counted by the channel's own clock (m_FrameIndex = the id of the frame being built, made
        // the presented id in OnFramePresented): the frame with id *m_FramesUntil - 1 is the last one waited for,
        // so it is sampled as not pending and the gate releases the reply on it (or later, if other work is).
        if ( m_FramesUntil && m_FrameIndex + 1 >= *m_FramesUntil )
        {
            m_FramesUntil.reset();
            ::Common::Profiling::Profiler::Get().EndCapture(); // a dump after the wait reads exactly its frames
            m_MemoryWindowClosing = true;                      // and the memory window its frames sampled
        }
        quiescence.Set( Control::PendingWork::FrameCount, m_FramesUntil.has_value() );
        // THE SAME PICTURE THE --shot GATE WAITS FOR (ShotRecordGate): a frame drawn while the reflection
        // captures are filled for the first time, or while textures are still landing, is not the scene - the
        // first Starter shot after boot came back with a black sky that the next frame had filled.
        // EXCEPT WHILE PLAY WAITS BEHIND THE LOADING OVERLAY (BlockOnSlowStreaming): then the picture IS the
        // loading screen over a dimmed world that is by definition still arriving, as in UE where a screenshot of
        // the loading screen is taken while the level streams. Waiting for the world's textures, HLODs, pipelines
        // and grass here could only end with the wait itself, so no capture could ever show the overlay
        // (WP-STREAM-SETTINGS wpset_block).
        const bool behindOverlay = PlayWaitsBehindOverlay();
        quiescence.Set( Control::PendingWork::ReflectionCaptures, reflectionCapturesFilling );
        quiescence.Set( Control::PendingWork::TexturesStreaming, texturesStreaming && !behindOverlay );
        // UE's HLOD editor subsystem loads an HLOD actor's package when it is to be shown; here its proxy file is
        // read on a worker (EditorHLODs), so a frame - and the reply to Build HLODs or a region change - waits for
        // the HLODs in view as it waits for streaming textures.
        quiescence.Set( Control::PendingWork::EditorHLODs, editorHLODsReading && !behindOverlay );
        // UE's Bake Materials is modal too: the reply to "Bake Material to Textures" waits for the offscreen
        // render and its five texture assets (Editor/Baking/MaterialBaking).
        // A per-mesh Bake Impostor is the same kind of modal offscreen bake (Editor/Baking/MeshImpostorBaking).
        quiescence.Set( Control::PendingWork::MaterialBake, ::Desert::Editor::Baking::IsBakeOfSelectionRunning() ||
                                                                 ::Desert::Editor::Baking::IsImpostorBakeRunning() );
        // Build Minimap the same way: the reply to `run "Build Minimap"` waits for the texture and the block's edit.
        quiescence.Set( Control::PendingWork::MiniMapBuild, miniMapBuildRunning );
        // UE's drop of a source file into the level imports it modally (the factory runs before the actor is
        // spawned). Here the import runs on a worker and the entity waits empty, so the reply to "Drop into the
        // viewport" waits for the mesh: a frame taken earlier showed an entity with no mesh (WP-FAR-2.scn).
        quiescence.Set( Control::PendingWork::MeshDrops, meshDropsLoading );
        // Asked of the run itself: it stays running until FinishCreateLandscape has applied it. Background work:
        // Create answers "started" at once and a client polls `state` until idle before photographing it.
        quiescence.Set( Control::BackgroundWork::LandscapeGenerate, Commands::IsCreatingLandscape() );
        // Build HLODs the same way (UE runs it as the World Partition builder commandlet's job behind a progress
        // notification): its world reads, cell builds and writes run on a JobSystem worker and its bakes over
        // editor frames, minutes on a large world, so `run "Build HLODs"` answers "started" and the editor stays
        // responsive; a client polls `state` (DesertCtl wait-idle) for its progress and outcome. Waiting for idle
        // also covers the editor HLODs it leaves to read (PendingWork::EditorHLODs) - and a Save or quit sent only
        // after it.
        quiescence.Set( Control::BackgroundWork::HLODBuild, hlodBuild );
        quiescence.Set( Control::BackgroundWork::LiveCoding, liveCoding );
        // The entries the frame decides are not this sampler's to write (kDecidedByTheFrame): the last built
        // frame's announcement owns them, so they cross into the fresh census as that frame left them.
        for ( const Control::PendingWork work : kDecidedByTheFrame )
            quiescence.Set( work, m_FrameQuiescence.Get( work ) );
        m_FrameQuiescence = quiescence;
    }

    void ControlService::LogLongFrameWindowIfPublished()
    {
        // The window holding the long frame closes on a later BeginFrame (time-based, or a `frames N` capture):
        // its rows are read once it is published, never guessed from the log lines around the frame.
        const auto& prof = Common::Profiling::Profiler::Get();
        if ( !m_LongFrameWindow || prof.PublishCount() <= *m_LongFrameWindow )
            return;
        m_LongFrameWindow.reset();
        for ( const Common::Profiling::HitchFrame& hitch : prof.LastHitches() )
        {
            std::string top;
            for ( const auto& [name, selfMs] : hitch.TopRows() )
                top += std::format( "{}{} {:.1f}", top.empty() ? "" : ", ", std::string_view( name ), selfMs );
            LOG_WARN( "[Control] long frame window: frame {} of {}: {:.1f} ms (median {:.1f} ms); top self: {}",
                      hitch.Frame, prof.LastWindowFrames(), hitch.FrameMs, hitch.MedianMs, top );
        }
        if ( !prof.LastHitches().empty() )
            return;
        // No frame of the window stood over 1.5x its median (a short window of long frames): its rows by self ms.
        std::vector<const Common::Profiling::ScopeResult*> rows;
        for ( const auto& row : prof.LastFrame() )
            rows.push_back( &row );
        const std::size_t top = std::min<std::size_t>( rows.size(), 8 );
        std::partial_sort( rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>( top ), rows.end(),
                           []( const auto* a, const auto* b ) { return a->SelfMs > b->SelfMs; } );
        std::string list;
        for ( std::size_t i = 0; i < top; ++i )
            list += std::format( "{}{} {:.1f}", list.empty() ? "" : ", ", std::string_view( rows[i]->Name ),
                                 rows[i]->SelfMs );
        LOG_WARN( "[Control] long frame window: {} frame(s), {:.1f} ms a frame, no hitch over the median; top self "
                  "a frame: {}",
                  prof.LastWindowFrames(), prof.LastFrameMs(), list );
    }

    std::optional<int32_t> ControlService::OnFramePresented( const BuiltFrame& built,
                                                             const bool        displacementUnsettled,
                                                             const bool subsurfaceHistoryConverging,
                                                             const bool materialPipelinesCompiling,
                                                             const bool grassInstancesSettling )
    {
        // WQH (11-22): a frame over kLongFrameMs since the last present is named with its serial, so a scenario's
        // hitch (a quality switch, a shot) reads as a line with its ms rather than as the profiler's "worst".
        {
            constexpr double kLongFrameMs = 250.0;
            const auto       now          = std::chrono::steady_clock::now();
            if ( m_LastPresent && m_ControlSocket.IsListening() )
            {
                const double ms = std::chrono::duration<double, std::milli>( now - *m_LastPresent ).count();
                if ( ms > kLongFrameMs )
                {
                    LOG_WARN( "[Control] long frame {}: {:.1f} ms since the previous present (over {:.0f} ms)",
                              built.Serial, ms, kLongFrameMs );
                    if ( !m_LongFrameWindow )
                        m_LongFrameWindow = Common::Profiling::Profiler::Get().PublishCount();
                }
            }
            m_LastPresent = now;
            LogLongFrameWindowIfPublished();
        }
        // The clock is not advanced here: ServiceChannel advances it when the next update begins its frame.
        // THE FRAME IS JUDGED BY ITS OWN CENSUS (@p built, OVERLAP-ON-3) plus the four entries the frame itself
        // decides, below. This is their ONLY writer (kDecidedByTheFrame): the channel's live census takes them
        // here and keeps them through every SampleFrameQuiescence until the next built frame is announced
        // (`state`, RecordWindowCaptureIfDue, MeasureHoldsFrame read them there).
        Control::EditorQuiescence judged = built.Quiescence;
        // The world behind the loading overlay is still arriving (SampleFrameQuiescence): its after-the-frame
        // entries describe what the dim hides.
        const bool behindOverlay  = PlayWaitsBehindOverlay();
        const auto noteAfterFrame = [&]( const Control::PendingWork work, const bool pending )
        {
            judged.Set( work, pending && !behindOverlay );
            m_FrameQuiescence.Set( work, pending && !behindOverlay );
        };
        // THE ONE ENTRY OF THE CENSUS TAKEN AFTER THE FRAME, NOT BEFORE IT, because only the frame itself decides
        // it: its renderer asks for the displaced twins, launches their tessellation and swaps in the ones that
        // landed, all while it is drawn. Sampled at OnUpdate it would describe the PREVIOUS frame - and the frame
        // after "Open Scene" or a Quality change had asked for nothing yet, read as settled, and was photographed
        // with the base mesh (DISPLACE 1_on: 4,696 tris drawn instead of 111,268).
        noteAfterFrame( Control::PendingWork::Displacement, displacementUnsettled );
        // The same kind of after-the-frame fact: the frame's renderer decides whether the scatter it just built
        // read a full history window (SSS-PROFILE 3_scale4: a shot right after `SubsurfaceScale 4` saw fresh
        // texels).
        noteAfterFrame( Control::PendingWork::SubsurfaceHistory, subsurfaceHistoryConverging );
        // Also decided by the frame itself (GRASS-SETTLE): a draw whose pipeline was still on a worker was drawn
        // with the default surface, so the frame is not the scene. UE's automated screenshot calls
        // FinishAllCompilation first; here the reply/shot waits for a frame with no stand-in (FIELD_Barn
        // 1_first: a grey-blue foliage patch with a straight edge, its GBuffer_TwoSided cell compiling).
        noteAfterFrame( Control::PendingWork::MaterialPipelines, materialPipelinesCompiling );
        // And the grass (GRASS-SETTLE p14): after a camera cut its instance buffers are sized by the previous
        // view's GPU count and the generator drops the rest, so a block of cells drew without its meshes until the
        // count came back. UE's automated screenshot waits for the async grass builds; here the reply waits for a
        // frame whose every grass variety read back within capacity (GrassRenderer::InstancesSettling).
        noteAfterFrame( Control::PendingWork::GrassInstances, grassInstancesSettling );

        // THE WINDOW SHOT'S OWN AFTER-THE-FRAME ENTRY. Its copy is recorded while the frame is built, on a frame
        // EXPECTED to settle (RecordWindowCaptureIfDue) - expected, because the four entries above are known only
        // now. A frame judged settled that recorded nothing answered with no picture ("no frame capture was
        // recorded for this frame": every shot.window of the WP sweep, 11-18); it is not the answer, the next one
        // holding its copy is. Judged only, never in the live census: `state` and the expectation read that one.
        const bool windowShotWaits = m_ControlInFlight &&
                                     m_ControlInFlight->Operation == Control::Op::ShotWindow &&
                                     m_ControlGate.Holding() == Control::GateSubject::Effect;
        judged.Set( Control::PendingWork::WindowCapture,
                    windowShotWaits && !m_Capture.WindowCaptureRecordedFor( built.Serial ) );
        // A copy this frame recorded and nobody collected (judged unsettled, timed out, abandoned) holds the one
        // capture slot: released once the judgement is over, so a later frame can record its own.
        struct DiscardUncollected
        {
            ViewportCapture& Capture;
            uint64_t         Frame;
            ~DiscardUncollected()
            {
                Capture.DiscardWindowCapture( Frame );
            }
        } discardUncollected{ m_Capture, built.Serial };

        if ( !m_ControlSocket.IsListening() )
            return std::nullopt;

        // A quit waits for its own answer to leave the machine. A client that asked the editor to close
        // and never heard back cannot tell a clean shutdown from a crash, and it is the last thing it
        // will ever hear from this process.
        if ( m_ControlQuitCode && !m_ControlSocket.HasUnsentOutput() )
        {
            const int32_t code = *m_ControlQuitCode;
            m_ControlQuitCode.reset();
            LOG_INFO( "[Control] quit requested; closing with status {}.", code );
            return code;
        }

        if ( !m_ControlInFlight )
            return std::nullopt;

        // A reply must reach the client that ASKED. Checked here as well as in ServiceControlChannel
        // because a shot's capture and its answer both happen on this side of the frame, and writing
        // either to a successor connection would hand one client another's picture.
        if ( AbandonControlRequestIfItsAskerIsGone() )
            return std::nullopt;

        // A frame burst writes each pose's image on the frame that ends the pose, before this frame is judged: the
        // last image is on disk when the frame that ends the wait answers it.
        if ( m_Burst )
            WriteBurstImage( built );

        // WHICH OF THE TWO WAITS this frame is being judged for, sampled BEFORE the verdict: a discharge
        // clears the subject, so asking afterwards would always answer "nothing".
        const Control::GateSubject holding = m_ControlGate.Holding();

        // The frame just presented is judged by the quiescence sampled while it was being BUILT, under the
        // serial of the update that built it (@p built, taken by value when the frame ended), never
        // the serial being built now: a present that lags must not answer a command served after its frame.
        const Control::GateVerdict verdict = m_ControlGate.ObserveFramePresented(
             built.Serial, judged, Control::FrameGate::Clock::now() );

        if ( verdict == Control::GateVerdict::Waiting || verdict == Control::GateVerdict::Idle )
            return std::nullopt;

        // THE READINESS HALF. The request has not run; this frame says whether it may.
        //
        // A discharge does nothing here on purpose: it leaves the request parked with an idle gate, which
        // is the one state ServiceControlChannel reads as "run this at the top of the next update". That
        // costs one frame and buys a single execution site for every control command — a request released
        // by this wait runs at exactly the point in the frame a request that never waited runs at.
        if ( holding == Control::GateSubject::Readiness )
        {
            if ( verdict == Control::GateVerdict::TimedOut )
            {
                m_ControlSocket.SendResponseLine( Control::FormatResponse( Control::Response::Failure(
                     m_ControlInFlight->Id,
                     Control::DescribeReadinessTimeout( judged, m_ControlGate.FramesWaited(),
                                                        m_ControlGate.Waited() ) ) ) );
                m_ControlInFlight.reset();
            }
            return std::nullopt;
        }

        // Unreachable while the two arms above are the only ways to arm the gate, and stated rather than
        // dereferenced: an Effect wait without a reply to release would be a request that ran and produced
        // nothing, which is the silent failure Response exists to make impossible.
        if ( !m_ControlPendingReply )
        {
            m_ControlSocket.SendResponseLine( Control::FormatResponse( Control::Response::Failure(
                 m_ControlInFlight->Id, "the channel held a reply-less request past its frame; that is a "
                                        "defect in the control channel, not in the request." ) ) );
            m_ControlInFlight.reset();
            return std::nullopt;
        }

        Control::Response reply = *m_ControlPendingReply;

        if ( verdict == Control::GateVerdict::TimedOut )
        {
            reply = Control::Response::Failure( m_ControlInFlight->Id,
                                                Control::DescribeSettleTimeout( judged,
                                                                                m_ControlGate.FramesWaited(),
                                                                                m_ControlGate.Waited() ) );
        }
        else if ( Control::IsShot( m_ControlInFlight->Operation ) )
        {
            // THE SHOT IS TAKEN HERE AND NOWHERE ELSE, and that is the whole reason this hook exists.
            // This instant — after present, before the next acquire — is the only one at which the frame
            // a person would be looking at exists as bytes on the device, and it is a frame this gate has
            // just certified as reflecting the command that came before it.
            std::string error;
            const bool  window = ( m_ControlInFlight->Operation == Control::Op::ShotWindow );
            if ( window )
            {
                // The pixels are collected now, on this frame; the PNG is a worker's, and the reply waits for it
                // (ServiceShotWrite) - the client still hears back only once the file is on disk.
                PendingShotWrite pending;
                if ( m_Capture.BeginWindowPng( m_ControlInFlight->Path, built.Serial, pending.Write, error ) )
                {
                    pending.Id             = m_ControlInFlight->Id;
                    pending.Client         = m_ControlInFlightClient;
                    pending.PixelsPerPoint = static_cast<double>( ::ImGui::GetIO().DisplayFramebufferScale.x );
                    m_ShotWrite            = std::move( pending );
                    m_ControlInFlight.reset();
                    m_ControlPendingReply.reset();
                    return std::nullopt;
                }
            }
            const bool written = !window && m_Capture.WriteViewportPng( m_ControlInFlight->Path, built.ViewportCopy.get() ) &&
                                 ( !m_ControlInFlight->Hdr || WriteViewportPfmBeside( m_ControlInFlight->Path ) );

            if ( written )
            {
                rfl::Generic::Object payload;
                payload["path"] = rfl::Generic( m_ControlInFlight->Path );
                // Named on the wire so a report cannot quote a viewport capture as a picture of the
                // editor. The two are different subjects and only one of them contains an interface.
                payload["subject"] = rfl::Generic( std::string( window ? "window" : "viewport" ) );
                // The unit a caller must divide by to aim `drag` / `input` from this picture: the window
                // capture is the swapchain, in framebuffer pixels; the viewport capture is drawn at the
                // viewport's size in points, so it is already in the channel's one unit.
                payload["pixelsPerPoint"] = rfl::Generic(
                     window ? static_cast<double>( ::ImGui::GetIO().DisplayFramebufferScale.x ) : 1.0 );
                reply              = Control::Response::Success( m_ControlInFlight->Id, std::move( payload ) );
            }
            else
            {
                reply = Control::Response::Failure(
                     m_ControlInFlight->Id,
                     error.empty() ? "the capture could not be written; the log has the reason." : error );
            }
        }

        // A frame burst answers with its images, or with the first one that could not be written.
        if ( m_Burst )
            reply = FinishBurst( reply );

        m_ControlSocket.SendResponseLine( Control::FormatResponse( reply ) );
        m_ControlInFlight.reset();
        m_ControlPendingReply.reset();
        return std::nullopt;
    }

    bool ControlService::ServiceShotWrite()
    {
        if ( !m_ShotWrite )
            return false;
        if ( m_ShotWrite->Write.Encode.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
            return true;
        const std::string error = m_Capture.FinishWindowPng( m_ShotWrite->Write );
        // The reply reaches the client that asked, or nobody (AbandonControlRequestIfItsAskerIsGone's rule).
        if ( !m_ControlSocket.HasClient() || m_ControlSocket.ClientGeneration() != m_ShotWrite->Client )
        {
            LOG_INFO( "[Control] the client that asked for shot {} is gone (generation {} -> {}); its file is "
                      "written, its reply is not sent.",
                      m_ShotWrite->Id, m_ShotWrite->Client, m_ControlSocket.ClientGeneration() );
            m_ShotWrite.reset();
            return true;
        }
        if ( !error.empty() )
        {
            m_ControlSocket.SendResponseLine(
                 Control::FormatResponse( Control::Response::Failure( m_ShotWrite->Id, error ) ) );
            m_ShotWrite.reset();
            return true;
        }
        rfl::Generic::Object payload;
        payload["path"]           = rfl::Generic( m_ShotWrite->Write.Path );
        payload["subject"]        = rfl::Generic( std::string( "window" ) );
        payload["pixelsPerPoint"] = rfl::Generic( m_ShotWrite->PixelsPerPoint );
        m_ControlSocket.SendResponseLine(
             Control::FormatResponse( Control::Response::Success( m_ShotWrite->Id, std::move( payload ) ) ) );
        m_ShotWrite.reset();
        return true;
    }

    Control::Response ControlService::ExecuteControlRequest( const Control::Request& request )
    {
        switch ( request.Operation )
        {
            case Control::Op::Commands:
            {
                rfl::Generic::Array entries;
                for ( const PaletteCommand& command : BuildDictionary() )
                {
                    rfl::Generic::Object entry;
                    entry["group"] = rfl::Generic( command.Group );
                    entry["label"] = rfl::Generic( command.Label );
                    entries.emplace_back( entry );
                }

                rfl::Generic::Object payload;
                payload["commands"] = rfl::Generic( entries );
                return Control::Response::Success( request.Id, std::move( payload ) );
            }

            case Control::Op::Run:
            {
                // ONE dictionary, built once, both resolved against and run out of. Building it twice —
                // once to look the command up and once to run it — would let the two disagree on any
                // frame where something opened or closed in between, and the command that ran would not
                // be the command that was found.
                //
                // WQH p2: only the GROUP'S providers are built (CommandRegistry::BuildGroup, the index the full
                // Builds learnt) - the whole dictionary cost ~0.5 s of the request's frame. An address the slice
                // does not hold is confirmed against the whole dictionary before it is refused, so a refusal's
                // suggestions and candidate count are the full ones and a group a provider has only just begun to
                // produce is still found (that Build re-teaches the index).
                const auto                                 buildStart = std::chrono::steady_clock::now();
                std::vector<PaletteCommand>                dictionary;
                std::vector<CommandRegistry::ProviderCost> costs;
                const Control::CommandAddress              wanted{ request.Group, request.Label };
                const bool                 sliced   = m_Commands.BuildGroup( request.Group, dictionary, &costs );
                Control::Resolution        resolved = Control::ResolveCommand( dictionary, wanted );
                bool whole = !sliced;
                if ( !resolved.Found )
                {
                    whole = true;
                    if ( sliced )
                        LOG_INFO( "[Control] run '{}' / '{}': not in the group's slice ({} command(s)); building the "
                                  "whole dictionary",
                                  request.Group, request.Label, dictionary.size() );
                    dictionary.clear();
                    costs.clear();
                    m_Commands.Build( dictionary, &costs );
                    resolved = Control::ResolveCommand( dictionary, wanted );
                }
                const auto runStart = std::chrono::steady_clock::now();

                if ( !resolved.Found )
                {
                    return Control::Response::Failure( request.Id,
                                                       Control::DescribeUnknownCommand( wanted, resolved ) );
                }

                // THE COMMAND'S OWN ANSWER IS THE REPLY'S. `Run()` returned void until A6-2, so this line
                // reported success for every command that had failed — a document that would not resolve,
                // a scene that would not save, an Apply that published nothing. A script driving the
                // editor could not stop on any of them, and the whole point of the exit status is that it
                // can be trusted (Tools/DesertCtl/Source/Main.cpp says so at the top).
                const auto ran = dictionary[resolved.Index].Run();
                // WQH: a `run` is named with its two costs, the dictionary and the command, in ms.
                std::string slowest;
                for ( std::size_t i = 0; i < std::min<std::size_t>( costs.size(), 3 ); ++i )
                    slowest += std::format( "{}{} {:.1f} ms", i ? ", " : "", costs[i].Owner, costs[i].Ms );
                LOG_INFO( "[Control] run '{}' / '{}': {} of {} command(s) built in {:.1f} ms (slowest: {}), "
                          "the command ran in {:.1f} ms",
                          request.Group, request.Label, whole ? "dictionary" : "the group's slice",
                          dictionary.size(),
                          std::chrono::duration<double, std::milli>( runStart - buildStart ).count(), slowest,
                          std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - runStart )
                               .count() );
                if ( !ran )
                {
                    return Control::Response::Failure( request.Id, std::format( "'{}' / '{}' ran and refused: {}",
                                                                                request.Group, request.Label,
                                                                                ran.GetError() ) );
                }
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Properties:
            {
                if ( request.Whose == Control::Subject::Modeling )
                {
                    return Control::Response::Success(
                         request.Id,
                         Control::PropertiesToJson(
                              Control::kSubjects[static_cast<std::size_t>( Control::Subject::Modeling )].Name,
                              Core::DescribeModelingState( Core::ModelingState::Get() ) ) );
                }
                if ( request.Whose == Control::Subject::Selection )
                {
                    const auto selected = SelectedTransform();
                    if ( !selected )
                        return Control::Response::Failure( request.Id, selected.GetError() );
                    return Control::Response::Success(
                         request.Id,
                         Control::PropertiesToJson(
                              Control::kSubjects[static_cast<std::size_t>( Control::Subject::Selection )].Name,
                              Core::DescribeSelectionTransform( selected.GetValue().second ) ) );
                }
                if ( request.Whose == Control::Subject::Viewport )
                {
                    // The camera the viewport looks through: the editor's fly camera, or in Play the
                    // GameplayCamera driven from the view target (what a write above moves).
                    const auto viewCamera =
                         m_Workspace.ActiveScene() ? m_Workspace.ActiveScene()->GetActiveCamera() : nullptr;
                    if ( viewCamera == nullptr )
                        return Control::Response::Failure( request.Id, NoEditorCameraReason() );
                    const glm::vec3 forward =
                         -glm::normalize( glm::vec3( glm::inverse( viewCamera->GetViewMatrix() )[2] ) );
                    const Graphic::DebugViewState& debugView = EditorPreferences::Get().DebugView;

                    return Control::Response::Success(
                         request.Id,
                         Control::PropertiesToJson(
                              Control::kSubjects[static_cast<std::size_t>( Control::Subject::Viewport )].Name,
                              DescribeViewportCamera(
                                   viewCamera->GetPosition(), forward, viewCamera->GetFOV(),
                                   debugView.ValidateGpuCulling, debugView.ForceVirtualGeometryCutRefusal,
                                   debugView.ForceVirtualGeometryPostCutRefusal, m_CameraDrive.SpinDegreesPerFrame,
                                   m_CameraDrive.GlideCmPerFrame, m_CameraDrive.TiltDegreesPerFrame ) ) );
                }

                if ( request.Whose == Control::Subject::Tool )
                {
                    if ( const auto on = ToolSubjectAvailable(); !on )
                        return Control::Response::Failure( request.Id, on.GetError() );
                    std::vector<ReflectedFieldRow> rows;
                    for ( const Core::FoliageToolRow& row : Core::kFoliageToolRows )
                        rows.push_back( { std::string( row.Name ), Core::FoliageToolRowType( row ),
                                          Core::FoliageToolRowText( row ) } );
                    return Control::Response::Success( request.Id, ReflectedRowsToJson( "tool", rows ) );
                }
                if ( request.Whose == Control::Subject::Entity || request.Whose == Control::Subject::World )
                {
                    auto scene = m_Workspace.ActiveScene();
                    if ( !scene )
                        return Control::Response::Failure( request.Id, "no scene is open" );
                    if ( request.Whose == Control::Subject::World )
                    {
                        std::vector<ReflectedFieldRow> rows =
                             DescribeReflectedFields( "SceneSettings", &scene->GetSettings() );
                        AppendWorldPartitionRows( *scene, rows );
                        return Control::Response::Success( request.Id, ReflectedRowsToJson( "world", rows ) );
                    }
                    auto entity = ControlEntity( *scene, request.Entity );
                    if ( !entity )
                        return Control::Response::Failure( request.Id, entity.GetError() );
                    ECS::Entity                    en = entity.GetValue();
                    std::vector<ReflectedFieldRow> rows;
                    for ( const ComponentEditorEntry& entry : ComponentWidgetRegistry::Get().Entries() )
                    {
                        if ( !entry.DataPtr || entry.ReflectedTypeName.empty() || !entry.Has( en ) )
                            continue;
                        auto block = DescribeReflectedFields( entry.ReflectedTypeName, entry.DataPtr( en ) );
                        rows.insert( rows.end(), block.begin(), block.end() );
                    }
                    return Control::Response::Success( request.Id, ReflectedRowsToJson( request.Entity, rows ) );
                }

                // `m_Documents` here on А6-1's side; О9-2 moved document OWNERSHIP out of the well into
                // Editor/Core/OpenDocuments.hpp and renamed the member, so the merged line asks the owner.
                ISubjectDocument* focused = m_Documents.Documents().Find( m_Documents.FocusedDocument() );
                if ( focused == nullptr )
                {
                    return Control::Response::Failure(
                         request.Id,
                         "no document has the focus, so there is nothing whose properties could be listed. "
                         "Open one — 'commands' offers an entry per openable asset under the group 'Open'. "
                         "The editor's own view is a subject of its own: ask with subject 'viewport'." );
                }
                return Control::Response::Success(
                     request.Id, Control::PropertiesToJson( DocumentDisplayName( focused->GetName() ),
                                                            focused->EditableProperties() ) );
            }

            case Control::Op::Set:
            {
                if ( request.Whose == Control::Subject::Viewport )
                    return SetViewportCameraProperty( request );
                if ( request.Whose == Control::Subject::Selection )
                {
                    // One undo step, the TransformCommand a gizmo drag records: the new values are written,
                    // then RecordTransformEdit reads them back as the "after" of the step.
                    const auto selected = SelectedTransform();
                    if ( !selected )
                        return Control::Response::Failure( request.Id, selected.GetError() );
                    const auto& [uuid, before] = selected.GetValue();
                    if ( request.Property == Core::kSelectionSunElevation ||
                         request.Property == Core::kSelectionSunAzimuth )
                        return SetSelectedSunAngle( request, uuid, before );
                    const auto after = Core::WriteSelectionTransform( before, request.Property, request.Value );
                    if ( !after )
                        return Control::Response::Failure( request.Id, after.GetError() );
                    const auto ref = m_Workspace.ActiveScene()->FindEntityByID( uuid );
                    if ( !ref )
                        return Control::Response::Failure(
                             request.Id, fmt::format( "the selected entity {} is not in the scene",
                                                      static_cast<uint64_t>( uuid ) ) );
                    const ECS::Entity entity = ref->get();
                    entity.SetLocalTransform( ECS::LocalTransform{
                         after.GetValue().Translation, after.GetValue().Rotation, after.GetValue().Scale } );
                    // In Play the live body / character moves with it (UE SetActorLocation, TeleportPhysics);
                    // otherwise the next step puts the entity back where physics has it.
                    entt::registry* registry = entity.GetRegistry();
                    auto*           physics  = m_Workspace.ActiveScene()->FindSystem<ECS::PhysicsECSSystem>();
                    if ( m_Play.InPlayMode() && registry != nullptr && physics != nullptr &&
                         physics->GetPhysicsWorld() != nullptr && ECS::HasLivePhysics( *registry, entity.GetHandle() ) )
                        ECS::TeleportPhysics( *physics->GetPhysicsWorld(), *registry, entity.GetHandle(),
                                              entity.GetWorldTransform() );
                    Commands::RecordTransformEdit( uuid, before.Translation, before.Rotation, before.Scale );
                    return Control::Response::Success( request.Id );
                }
                if ( request.Whose == Control::Subject::Tool )
                {
                    if ( const auto on = ToolSubjectAvailable(); !on )
                        return Control::Response::Failure( request.Id, on.GetError() );
                    if ( const auto written = Core::SetFoliageToolProperty( request.Property, request.Text );
                         !written )
                        return Control::Response::Failure( request.Id, written.GetError() );
                    return Control::Response::Success( request.Id );
                }
                if ( request.Whose == Control::Subject::Modeling )
                {
                    if ( const auto written = Core::SetModelingStateProperty( Core::ModelingState::Get(),
                                                                              request.Property, request.Value );
                         !written )
                        return Control::Response::Failure( request.Id, written.GetError() );
                    return Control::Response::Success( request.Id );
                }

                if ( request.Whose == Control::Subject::Entity || request.Whose == Control::Subject::World )
                {
                    // THE DETAILS PANEL'S WRITE (UE Remote Control: a property by path): the reflected field,
                    // WriteField's admission rules, the same undo record — so it is undoable and dirties the
                    // scene.
                    auto scene = m_Workspace.ActiveScene();
                    if ( !scene )
                        return Control::Response::Failure( request.Id, "no scene is open" );
                    // The World Partition window's per-user state (WP-EDITOR-HLOD): the map selection Load Region loads
                    // and the editor HLODs' view - the editor's, not the world's, so no undo entry. Before the world's
                    // own WorldPartition block, whose prefix it shares.
                    if ( request.Whose == Control::Subject::World &&
                         request.Property.starts_with( "WorldPartitionEditor." ) )
                    {
                        WorldPartitionPanel* window = nullptr;
                        for ( const auto& panel : m_Panels )
                            if ( auto* found = dynamic_cast<WorldPartitionPanel*>( &*panel ) )
                                window = found;
                        if ( window == nullptr )
                            return Control::Response::Failure( request.Id,
                                                               "the World Partition window does not exist" );
                        if ( const auto set = window->SetEditorProperty( request.Property, request.Text ); !set )
                            return Control::Response::Failure( request.Id, set.GetError() );
                        return Control::Response::Success( request.Id );
                    }
                    if ( request.Whose == Control::Subject::World &&
                         request.Property.starts_with( "WorldPartition" ) )
                    {
                        if ( const auto edited =
                                  SetWorldPartitionProperty( scene, request.Property, request.Text );
                             !edited )
                            return Control::Response::Failure( request.Id, edited.GetError() );
                        return Control::Response::Success( request.Id );
                    }
                    const std::size_t dot = request.Property.find( '.' );
                    if ( dot == std::string::npos )
                        return Control::Response::Failure(
                             request.Id, std::format( "'{}' is not <Type>.<Field>; ask 'properties' for the names",
                                                      request.Property ) );
                    const std::string typeName  = request.Property.substr( 0, dot );
                    const std::string fieldPath = request.Property.substr( dot + 1 );

                    if ( request.Whose == Control::Subject::World )
                    {
                        if ( typeName != "SceneSettings" )
                            return Control::Response::Failure(
                                 request.Id,
                                 std::format( "the world's properties are SceneSettings.*, not '{}'", typeName ) );
                        if ( const auto written =
                                  SetReflectedFieldFromText( &scene->GetSettings(), typeName, fieldPath,
                                                             request.Text, CommandHistory::Get() );
                             !written )
                            return Control::Response::Failure( request.Id, written.GetError() );
                        return Control::Response::Success( request.Id );
                    }

                    auto entity = ControlEntity( *scene, request.Entity );
                    if ( !entity )
                        return Control::Response::Failure( request.Id, entity.GetError() );
                    ECS::Entity                 en    = entity.GetValue();

                    // THE PREFAB INSTANCE'S STREAMING ROW (WP21-WHOLE): the Details "Prefab" component is a custom
                    // widget, not a reflected block, so its one authored field is addressed here by the name the
                    // widget shows it under. Text: Prefab (follow the prefab), Partitioned or Standalone.
                    if ( typeName == "Prefab" && fieldPath == "RuntimeBehavior" )
                    {
                        if ( !en.HasComponent<ECS::PrefabComponent>() )
                            return Control::Response::Failure(
                                 request.Id, std::format( "entity {} is no prefab instance", request.Entity ) );
                        auto& link = en.GetComponent<ECS::PrefabComponent>();
                        if ( request.Text == "Prefab" )
                            link.RuntimeBehavior.reset();
                        else if ( request.Text == "Partitioned" )
                            link.RuntimeBehavior = Assets::PrefabRuntimeBehavior::Partitioned;
                        else if ( request.Text == "Standalone" )
                            link.RuntimeBehavior = Assets::PrefabRuntimeBehavior::Standalone;
                        else
                            return Control::Response::Failure(
                                 request.Id,
                                 std::format(
                                      "Prefab.RuntimeBehavior is Prefab, Partitioned or Standalone, not '{}'",
                                      request.Text ) );
                        scene->MarkModifiedSubtree( en );
                        return Control::Response::Success( request.Id );
                    }

                    // THE ENTITY'S NAME (UE the actor label: Outliner F2 / Details header): the TagComponent is no
                    // scene block (the name is the record's own), so it is addressed as Tag.Tag and written by the
                    // Outliner's rename command - one undo step, the entity's file marked for the partitioned
                    // save.
                    if ( typeName == "Tag" && fieldPath == "Tag" )
                    {
                        if ( request.Text.empty() )
                            return Control::Response::Failure( request.Id,
                                                               "Tag.Tag is the entity's name; it is not "
                                                               "empty" );
                        const auto entityWord = ControlEntityId( request.Entity );
                        if ( !entityWord )
                            return Control::Response::Failure( request.Id, entityWord.GetError() );
                        Commands::Rename( entityWord.GetValue(), request.Text );
                        return Control::Response::Success( request.Id );
                    }

                    // THE WORLD PARTITION SECTION'S "Is Spatially Loaded" ROW (UE AActor::bIsSpatiallyLoaded): a
                    // checkbox over the AlwaysLoaded marker (WorldPartitionDetails.cpp), addressed by the name the
                    // row shows. One undo step, as the checkbox records it.
                    if ( typeName == "WorldPartition" && fieldPath == "IsSpatiallyLoaded" )
                    {
                        if ( request.Text != "true" && request.Text != "false" )
                            return Control::Response::Failure(
                                 request.Id,
                                 std::format( "WorldPartition.IsSpatiallyLoaded is true or false, not '{}'",
                                              request.Text ) );
                        const bool         spatial  = request.Text == "true";
                        const auto         entityWord = ControlEntityId( request.Entity );
                        const Common::UUID entityId   = entityWord.GetValue();
                        Core::SelectionManager::SetSelected( entityId );
                        if ( spatial == !en.HasComponent<ECS::AlwaysLoadedComponent>() )
                            return Control::Response::Success( request.Id );
                        Commands::MutateEntityUndoable( entityId,
                                                        [&en, spatial]
                                                        {
                                                            if ( spatial )
                                                                en.RemoveComponent<ECS::AlwaysLoadedComponent>();
                                                            else
                                                                en.AddComponent<ECS::AlwaysLoadedComponent>();
                                                        } );
                        scene->MarkModifiedSubtree( en );
                        return Control::Response::Success( request.Id );
                    }

                    const ComponentEditorEntry* found = nullptr;
                    for ( const ComponentEditorEntry& entry : ComponentWidgetRegistry::Get().Entries() )
                        if ( entry.DataPtr && ( entry.ReflectedTypeName == typeName || entry.Name == typeName ) &&
                             entry.Has( en ) )
                            found = &entry;
                    if ( found == nullptr )
                    {
                        // A component with no reflected block (Script: a list of slots of variant values) is set
                        // from its scene block's JSON for that member, as one undo step - selected first, as the
                        // Details panel that edits it has it selected.
                        const auto entityWord = ControlEntityId( request.Entity );
                        Core::SelectionManager::SetSelected( entityWord.GetValue() );
                        if ( const auto written = Commands::SetComponentBlockMember(
                                  entityWord.GetValue(), typeName, fieldPath, request.Text );
                             !written )
                        {
                            LOG_WARN( "[Control] set {} {} refused: {}", request.Entity, request.Property,
                                      written.GetError() );
                            return Control::Response::Failure( request.Id,
                                                               std::format( "{} (entity {}; ask 'properties')",
                                                                            written.GetError(), request.Entity ) );
                        }
                        scene->MarkModifiedSubtree( en );
                        return Control::Response::Success( request.Id );
                    }

                    // Selected first, as a person editing it in Details has it selected: the undo record
                    // and the panel's view of the edit are then the ones a hand edit produces.
                    const auto         entityWord = ControlEntityId( request.Entity );
                    const Common::UUID entityId   = entityWord.GetValue();
                    Core::SelectionManager::SetSelected( entityId );
                    // Only this entity's file is rewritten by the next save (WP17), as from Details.
                    const CommandHistory::FieldSubject fieldSubject( entityId );
                    // The undo and redo of this edit reach the component again through the same entry's
                    // EditData (entity + type), so they end in the component's writer as the edit does and never
                    // hold an address inside EnTT storage.
                    const ReflectedEditRoute route =
                         [weakScene = std::weak_ptr<::Desert::Core::Scene>( scene ), entityId,
                          reflectedType = found->ReflectedTypeName]( const std::function<void( void* )>& write )
                    {
                        const auto owner = weakScene.lock();
                        if ( !owner )
                            return false;
                        auto ref = owner->FindEntityByID( entityId );
                        if ( !ref )
                            return false;
                        ECS::Entity target = ref->get(); // a handle: a copy names the same entity
                        for ( const ComponentEditorEntry& entry : ComponentWidgetRegistry::Get().Entries() )
                            if ( entry.DataPtr && entry.ReflectedTypeName == reflectedType && entry.Has( target ) )
                            {
                                if ( entry.EditData )
                                    entry.EditData( target, write );
                                else
                                    write( entry.DataPtr( target ) );
                                return true;
                            }
                        return false;
                    };
                    Common::BoolResultStr written = Common::MakeSuccess( true );
                    const auto            edit    = [&]( void* data )
                    {
                        written = SetReflectedFieldFromText( data, found->ReflectedTypeName, fieldPath,
                                                             request.Text, CommandHistory::Get(), route );
                    };
                    if ( found->EditData )
                        found->EditData( en, edit );
                    else
                        edit( found->DataPtr( en ) );
                    if ( !written )
                    {
                        // Named in the editor's log as well as in the reply: a scenario that expects the refusal
                        // reads its reason there.
                        LOG_WARN( "[Control] set {} {} '{}' refused: {}", request.Entity, request.Property,
                                  request.Text, written.GetError() );
                        return Control::Response::Failure( request.Id, written.GetError() );
                    }
                    return Control::Response::Success( request.Id );
                }

                // THE FOCUSED DOCUMENT AND NO OTHER. A property named without a document would have to be
                // searched for across every open window, and the first match would win — which is a
                // different document from the one the person or the capture is looking at, on any frame
                // where two materials declare the same parameter. They almost all do.
                ISubjectDocument* focused = m_Documents.Documents().Find( m_Documents.FocusedDocument() );
                if ( focused == nullptr )
                {
                    return Control::Response::Failure(
                         request.Id,
                         std::format( "no document has the focus, so '{}' belongs to nothing. Open the "
                                      "document first; 'state' names the one that has the focus.",
                                      request.Property ) );
                }

                if ( const auto written = focused->SetEditableProperty( request.Property, request.Value );
                     !written )
                {
                    return Control::Response::Failure( request.Id, written.GetError() );
                }
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Advance:
            {
                // The scenario's wait for gameplay (a fall, a trigger): held behind the gate until Play's
                // simulated clock has moved on by the asked seconds -- the client sleeps nowhere.
                const auto now = PlaySimulatedSeconds();
                if ( !now )
                    return Control::Response::Failure(
                         request.Id, "'advance' waits for Play's simulated time: press Play first (the scene "
                                     "has no running physics world)." );
                m_AdvanceUntil = *now + static_cast<double>( request.Value[0] );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Frames:
            {
                // The scenario's frame wait (UE FWaitForFrames): the frame being built now is the first of the
                // asked count; nothing is sent to the editor, unlike the zero-length `drag` it replaces.
                if ( !request.Burst )
                    m_FramesUntil = m_FrameIndex + static_cast<uint64_t>( request.Value[0] );
                else
                {
                    // A FRAME BURST (Common::FrameBurst, UE Movie Render Queue): the active scene's views are cut
                    // as a placed pose cuts them, then every frame of the burst is counted - none renders between
                    // two of them - so two plays of one burst give the same images. It needs a scene, not the
                    // editor camera: in Play the pose is the world's fixed step and the view the game's.
                    if ( !m_Workspace.ActiveScene() )
                        return Control::Response::Failure( request.Id, std::string( NoSceneReason ) );
                    // In Play a pose is one fixed step of the world's clock (DrivenFrameSeconds); a Play without
                    // one would run the series on the wall clock and hand over images that are no steps at all.
                    const std::optional<double> playClock = PlaySimulatedSeconds();
                    if ( m_Play.InPlayMode() && !playClock )
                        return Control::Response::Failure(
                             request.Id,
                             "a series in Play steps the world's clock once per pose, and this Play has "
                             "none to step (the scene has no running physics world)." );
                    // From the cut on, the texture streamer settles every move before a frame is drawn
                    // (StreamingBlock), so a replay samples the mips its own frames asked for (GRASS-FLICKER-CYCLE
                    // D7: the quiescence wait holds only uncounted frames, and every burst frame is counted).
                    CutBurstViews();
                    m_Burst.reset(); // the old owner lets the streamer go before the new one holds it
                    Runtime::TextureService& textures = *Runtime::ResourceRegistry::GetTextureService();
                    m_Burst.emplace( RunningBurst{ *request.Burst, m_FrameIndex, playClock,
                                                   m_Workspace.ActiveScene(),
                                                   StreamingBlock{ textures, m_StreamingHolders } } );
                    m_FramesUntil = m_FrameIndex + static_cast<uint64_t>( request.Burst->TotalFrames() );
                }
                // MEM-BUDGET2 D1: the memory window of these counted frames, both forms - the renderer's frame
                // sample folds the allocator's sums into it, the update after the last one closes it with the split.
                Graphic::MemoryWatch::OpenWindow();
                m_MemoryWindowClosing = false;
                // CLOUD-MARCH-COST-4: the wait is also the profiler's frame-exact capture, so a profile-dump
                // after it averages these frames (a whole 360-frame turn), not the last 0.5 s bucket.
                ::Common::Profiling::Profiler::Get().BeginCapture();
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Measure:
                return SetMeasure( request );
            case Control::Op::ProfileDump:
            {
                // UE ProfileGPU from a live session: the one writer of the per-pass table, the same call a
                // headless --shot ends with (ShotDirector::EndFrame), so both runs log identical rows. The table
                // goes to editor.log; the reply only says it was written.
                ProfilerWindow::DumpProfilerToLog( m_Workspace.PrimaryRenderer(), m_Workspace.ActiveScene().get() );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::FrameLog:
                // UE CSV profiler's named capture; the rows are the Play session's frame log (FrameLogRecorder).
                return Control::Response::From( request.Id,
                                                m_Play.FrameLog().Apply( request.LogAction, request.Segment ) );

            case Control::Op::LwcProbe:
            {
                const auto id = ControlEntityId( request.Entity );
                if ( !id )
                    return Control::Response::Failure( request.Id, id.GetError() );
                return Control::Response::From( request.Id, m_Play.ProbeLwc( id.GetValue() ) );
            }

            case Control::Op::Lua:
            {
                // THE EDITOR'S LUA CONSOLE, BY SOCKET (DEFORM-FIELD): the chunk runs in a console sandbox bound to
                // the open scene - in Play, the played copy - under that scene's WorldContext (RunString opens
                // it), so World.* reaches the same world a script component does. A script error is the reply.
                auto scene = m_Workspace.ActiveScene();
                if ( !scene )
                    return Control::Response::Failure( request.Id, "no scene is open" );
                Scripting::ScriptEngine engine( scene.get() );
                if ( const auto ran = engine.RunString( request.Code ); !ran )
                    return Control::Response::Failure( request.Id, std::format( "lua: {}", ran.GetError() ) );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Select:
            {
                // An outliner click (UE: selecting the actor in the World Outliner): what the gameplay debugger
                // and Details then follow. The entity must exist in the open scene - in Play, the played copy.
                auto scene = m_Workspace.ActiveScene();
                if ( !scene )
                    return Control::Response::Failure( request.Id, "no scene is open" );
                if ( const auto entity = ControlEntity( *scene, request.Entity ); !entity )
                    return Control::Response::Failure( request.Id, entity.GetError() );
                const auto entityWord = ControlEntityId( request.Entity );
                Core::SelectionManager::SetSelected( entityWord.GetValue() );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Spawn:
            {
                // UE REMOTE CONTROL'S SpawnActor: the asset lands at the world point as a new entity through the
                // viewport's own drop body (the mouse's and the palette's), so it is selected, one undo step,
                // marks the scene and its World Partition cell like a drop by hand. The point is exact (no
                // surface to rest on: the caller placed it); the id, when named, is the entity's UUID.
                auto scene = m_Workspace.ActiveScene();
                if ( !scene )
                    return Control::Response::Failure( request.Id, "no scene is open" );
                Common::UUID id;
                if ( !request.Entity.empty() )
                {
                    const auto named = ControlEntityId( request.Entity );
                    if ( !named || named.GetValue().IsNull() || request.Entity == "selected" )
                        return Control::Response::Failure(
                             request.Id, std::format( "spawn --id '{}': a new entity takes a non-zero decimal UUID",
                                                      request.Entity ) );
                    id = named.GetValue();
                }
                // The asset as the Content Browser names it: under the project's Content folder (`Content/...`
                // or relative to it), or an absolute path.
                std::filesystem::path asset( request.Path );
                if ( asset.is_relative() )
                    asset = Common::Constants::Path::ASSETS_PATH / Control::ProtocolDetail::AssetKeyOf( request.Path );
                if ( std::error_code ec; !std::filesystem::is_regular_file( asset, ec ) )
                    return Control::Response::Failure( request.Id,
                                                       std::format( "spawn: no asset file '{}'", asset.generic_string() ) );
                const glm::vec3 point( request.Value[0], request.Value[1], request.Value[2] );
                std::string     extension = asset.extension().string();
                std::transform( extension.begin(), extension.end(), extension.begin(),
                                []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );
                // A PREFAB lands through the viewport's prefab drop; its entities' ids are minted by the
                // instantiation (PrefabFactory, nested instances included), so it is addressed as 'selected'.
                if ( extension == Common::Constants::Extensions::PREFAB_EXTENSION )
                {
                    if ( !id.IsNull() )
                        return Control::Response::Failure(
                             request.Id, "spawn --id: a prefab's entity ids are minted by its instantiation; "
                                         "spawn it without --id and address its root as 'selected'" );
                    if ( const auto placed =
                              ViewportPanel::DropPrefabIntoActiveViewport( asset.generic_string(), point );
                         !placed )
                        return Control::Response::Failure( request.Id, placed.GetError() );
                    return Control::Response::Success( request.Id );
                }
                const bool mesh = extension == Common::Constants::Extensions::STATIC_MESH ||
                                  extension == Common::Constants::Extensions::SKINNED_MESH ||
                                  extension == ".fbx" || extension == ".obj" || extension == ".gltf" ||
                                  extension == ".glb" || extension == ".blend";
                if ( !mesh )
                    return Control::Response::Failure(
                         request.Id, std::format( "spawn: '{}' is not a mesh (.stmesh, .skmesh, a model source) "
                                                  "or a prefab - nothing to place",
                                                  asset.generic_string() ) );
                const ActorDrop::Target target{ point, std::nullopt };
                if ( const auto placed =
                          ViewportPanel::DropMeshIntoActiveViewport( asset.generic_string(), target, id );
                     !placed )
                    return Control::Response::Failure( request.Id, placed.GetError() );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::AddComponent:
            {
                // DETAILS' ADD COMPONENT (UE: the Details panel's +Add): selected first, as a person adding it
                // has the entity selected, then the menu's own undoable add.
                auto scene = m_Workspace.ActiveScene();
                if ( !scene )
                    return Control::Response::Failure( request.Id, "no scene is open" );
                auto entity = ControlEntity( *scene, request.Entity );
                if ( !entity )
                    return Control::Response::Failure( request.Id, entity.GetError() );
                ECS::Entity                 en    = entity.GetValue();
                const ComponentEditorEntry* found = nullptr;
                for ( const ComponentEditorEntry& entry : ComponentWidgetRegistry::Get().Entries() )
                    if ( entry.Name == request.Component || entry.ReflectedTypeName == request.Component )
                        found = &entry;
                if ( found == nullptr )
                    return Control::Response::Failure(
                         request.Id,
                         std::format( "no component '{}' in the Add Component menu", request.Component ) );
                const auto entityWord = ControlEntityId( request.Entity );
                Core::SelectionManager::SetSelected( entityWord.GetValue() );
                if ( const auto added = AddComponentUndoable( en, *found ); !added )
                    return Control::Response::Failure( request.Id, added.GetError() );
                return Control::Response::Success( request.Id );
            }
            case Control::Op::SaveAs:
            {
                // File -> Save's one save path under a new name (SceneFiles::SaveOpenSceneAs); a refusal
                // names why — an existing file is never overwritten.
                if ( const auto saved = m_SceneFiles.SaveOpenSceneAs( request.SceneName ); !saved )
                    return Control::Response::Failure( request.Id, saved.GetError() );
                return Control::Response::Success( request.Id );
            }
            case Control::Op::Migrate:
            {
                // The Content Browser's one migrate path (MigrateDialog.hpp MigrateAsset): plan, execute a plan with
                // no refusal, one [AssetMigrate] line in the log; a refusal answers with that line as the error.
                const auto migrated = MigrateAsset( request.MigrateAsset, request.MigrateTarget );
                if ( !migrated )
                    return Control::Response::Failure( request.Id, migrated.GetError() );
                Common::Json::Object payload;
                payload["report"] = Common::Json::Value( migrated.GetValue() );
                return Control::Response::Success( request.Id, std::move( payload ) );
            }
            case Control::Op::ImportScene:
            {
                // The one scene import (SourceScene.hpp ImportSourceScene: read, build, one [SceneImport] line,
                // the stored report for an unchanged source); a refusal answers with its reason as the error.
                SourceSceneBuildOptions options;
                options.DefaultPawn = request.ImportPawn;
                const auto imported = ImportSourceScene( request.ImportSource, request.ImportScene, options );
                if ( !imported )
                    return Control::Response::Failure( request.Id, imported.GetError() );
                const SourceSceneReport& report = imported.GetValue();
                const auto               count  = []( const uint64_t value )
                { return Common::Json::Value( static_cast<int64_t>( value ) ); };
                const auto subjects = []( const std::vector<SourceSceneNote>& notes )
                {
                    Common::Json::Value::Array named;
                    named.reserve( notes.size() );
                    for ( const auto& note : notes )
                        named.push_back( Common::Json::Value( note.Subject + ": " + note.Reason ) );
                    return Common::Json::Value( std::move( named ) );
                };
                Common::Json::Object payload;
                payload["sourceInstances"] = count( report.Source.Instances );
                payload["sourceObjects"]   = count( report.Source.Objects );
                payload["sourceMeshes"]    = count( report.Source.UniqueMeshes );
                payload["sourceTriangles"] = count( report.Source.Triangles );
                payload["instances"]       = count( report.InstancesWritten );
                payload["objects"]         = count( report.ObjectsWritten );
                payload["meshes"]          = count( report.MeshesWritten );
                payload["materials"]       = count( report.MaterialsWritten );
                payload["textures"]        = count( report.TexturesWritten );
                payload["fields"]          = count( report.FoliageFields );
                payload["colliding"]       = count( report.CollidingMeshes );
                payload["upToDate"]        = Common::Json::Value( report.UpToDate );
                payload["excluded"]        = subjects( report.Excluded );
                payload["approximated"]    = subjects( report.Approximated );
                return Control::Response::Success( request.Id, std::move( payload ) );
            }

            case Control::Op::NnCheck:
                return Control::Response::Failure(
                     request.Id, "nn-check reached ExecuteControlRequest; it is submitted by RunControlRequest "
                                 "(SubmitNnCheck) and answered by ServiceNnCheck: a control-channel defect" );

            case Control::Op::State:
            {
                if ( const auto valid = Control::ValidateSections( request.Sections ); !valid )
                    return Control::Response::Failure( request.Id, valid.GetError() );

                return Control::Response::Success( request.Id,
                                                   Control::ToJson( TakeEditorSnapshot(), request.Sections ) );
            }

            case Control::Op::ShotWindow:
            case Control::Op::ShotViewport:
            case Control::Op::Quit:
                // Nothing happens now. A shot's capture belongs to the settled frame this request is about
                // to wait for, and is taken in OnFramePresented; answering here would be a picture of the
                // frame BEFORE the commands that preceded it had been drawn. A quit is acted on by the
                // caller only after this success has been sent (m_ControlQuitCode), so the script hears it.
                return Control::Response::Success( request.Id );

            case Control::Op::Drag:
            {
                const auto target =
                     Control::PointerInjection::FreshTarget( request.Whose, ::ImGui::GetFrameCount() );
                if ( !target )
                {
                    return Control::Response::Failure(
                         request.Id, request.Whose == Control::Subject::Viewport
                                          ? "no level viewport image was drawn in the last frame."
                                          : "no document view (the Animation window's preview) was drawn in the "
                                            "last frame; open and focus one first." );
                }
                const auto plan = Control::PointerDrag::Plan(
                     *target, { request.Value[0], request.Value[1], request.Value[2], request.Value[3] },
                     request.Steps.value_or( Control::PointerDrag::kDefaultSteps ) );
                if ( !plan.IsSuccess() )
                    return Control::Response::Failure( request.Id, plan.GetError() );
                const auto mods = Control::ParseInputModifiers( request.DragModifiers );
                if ( !mods.IsSuccess() )
                    return Control::Response::Failure( request.Id, mods.GetError() );
                if ( const auto armed =
                          Control::PointerInjection::Arm( plan.GetValue().WithModifiers( mods.GetValue() ) );
                     !armed.IsSuccess() )
                    return Control::Response::Failure( request.Id, armed.GetError() );
                return Control::Response::Success( request.Id );
            }

            case Control::Op::Input:
            {
                const ImGuiViewport* mainViewport = ::ImGui::GetMainViewport();
                ImVec2               origin( 0.0f, 0.0f );
                if ( !request.Panel.empty() )
                {
                    // The refusal names the panels that WERE drawn, by the name this lookup accepts: the level
                    // viewport is the panel "Scene" (ViewportPanel's "Scene###scene"), and a script that guessed
                    // another word hears the right one instead of only that its guess was wrong.
                    const ImGuiWindow* window = nullptr;
                    std::string        drawn;
                    for ( const auto& panel : m_Panels )
                    {
                        if ( !panel->GetVisibility() )
                            continue;
                        const ImGuiWindow* candidate =
                             ::ImGui::FindWindowByName( PanelDisplayTitle( panel->GetName() ).c_str() );
                        if ( candidate == nullptr || !candidate->WasActive )
                            continue;
                        const std::string shown = PanelShownName( panel->GetName() );
                        drawn += std::format( "{}'{}'", drawn.empty() ? "" : ", ", shown );
                        if ( panel->GetName() == request.Panel || shown == request.Panel )
                            window = candidate;
                    }
                    if ( window == nullptr )
                        return Control::Response::Failure(
                             request.Id,
                             std::format( "no open panel named '{}' was drawn in the last frame; drawn: {}.",
                                          request.Panel, drawn.empty() ? "none" : drawn ) );
                    if ( !Control::IsKeyInputKind( request.InputKind ) &&
                         ( request.Value[0] < 0.0f || request.Value[1] < 0.0f ||
                           request.Value[0] >= window->Size.x || request.Value[1] >= window->Size.y ) )
                        return Control::Response::Failure(
                             request.Id,
                             std::format( "({}, {}) lies outside '{}', which is {}x{} points.", request.Value[0],
                                          request.Value[1], request.Panel, window->Size.x, window->Size.y ) );
                    origin = ImVec2( window->Pos.x - mainViewport->Pos.x, window->Pos.y - mainViewport->Pos.y );
                }
                auto plan = Control::PlanInput(
                     request.InputKind, origin.x + request.Value[0], origin.y + request.Value[1],
                     request.Button.value_or( Control::kLeftMouseButton ), request.Key, request.Paths );
                if ( !plan.IsSuccess() )
                    return Control::Response::Failure( request.Id, plan.GetError() );
                if ( const auto armed = Control::InputInjection::Arm( plan.ExtractValue() ); !armed.IsSuccess() )
                    return Control::Response::Failure( request.Id, armed.GetError() );
                return Control::Response::Success( request.Id );
            }
        }

        // Unreachable while every Op is handled above, and stated rather than left to fall off the end:
        // an Op added without a case here would otherwise return a default-constructed response, which is
        // a failure with nothing said — the one thing Response is built to make impossible.
        return Control::Response::Failure( request.Id,
                                           "this operation parsed but has no implementation; that is a "
                                           "defect in the control channel." );
    }

    std::vector<PaletteCommand> ControlService::BuildDictionary() const
    {
        std::vector<PaletteCommand> commands;
        m_Commands.Build( commands );
        return commands;
    }

    std::string ControlService::NoEditorCameraReason() const
    {
        if ( !m_Workspace.ActiveScene() )
            return std::string( NoSceneReason );
        return "the active view has no camera this command can address: it addresses the editor's fly camera "
               "(in Play only the pose and the lens of the camera entity the player looks through, never a glide, "
               "spin or tilt). Open a scene view, or leave Play ('Action' / 'Stop').";
    }

    // `selection set SunElevation|SunAzimuth <deg>`: the Details direction widget's two numbers, through the same
    // rule (ECS::Rules::SunAngles -> ECS::AimDirectionalLight) and the same one-step TransformCommand.
    Control::Response ControlService::SetSelectedSunAngle( const Control::Request& request, Common::UUID uuid,
                                                           const Core::SelectionTransform& before )
    {
        const auto ref = m_Workspace.ActiveScene()->FindEntityByID( uuid );
        if ( !ref )
            return Control::Response::Failure(
                 request.Id, fmt::format( "the selected entity {} is not in the scene", static_cast<uint64_t>( uuid ) ) );
        const ECS::Entity entity = ref->get();
        if ( !entity.HasComponent<ECS::DirectionLightComponent>() )
            return Control::Response::Failure(
                 request.Id, fmt::format( "'{}' is a directional light's property; the selected entity {} has no "
                                          "Directional Light component",
                                          request.Property, static_cast<uint64_t>( uuid ) ) );
        if ( request.Value.size() != 1 || !std::isfinite( request.Value[0] ) )
            return Control::Response::Failure(
                 request.Id, fmt::format( "'{}' takes one finite number of degrees", request.Property ) );
        entt::registry&         registry = *entity.GetRegistry();
        ECS::Rules::SunAngles   angles   = ECS::Rules::SunAnglesFromToward(
             ECS::Rules::AtmosphereSunDirection( ECS::WorldRotation( registry, entity.GetHandle() ) ) );
        if ( request.Property == Core::kSelectionSunElevation )
            angles.ElevationDeg = glm::clamp( request.Value[0], -90.0f, 90.0f );
        else
            angles.AzimuthDeg = request.Value[0];
        ECS::AimDirectionalLight( registry, entity.GetHandle(), -ECS::Rules::TowardSunFromAngles( angles ) );
        Commands::RecordTransformEdit( uuid, before.Translation, before.Rotation, before.Scale );
        return Control::Response::Success( request.Id );
    }

    Common::ResultStr<std::pair<Common::UUID, Core::SelectionTransform>> ControlService::SelectedTransform() const
    {
        using Result        = std::pair<Common::UUID, Core::SelectionTransform>;
        const auto selected = Core::SelectionManager::GetSelected();
        if ( Core::SelectionManager::Count() != 1 || !selected.has_value() )
            return Common::MakeFormattedError<Result>(
                 "the selection subject is one selected entity, and {} are selected. Select one first: 'run "
                 "Entity <tag>'.",
                 Core::SelectionManager::Count() );
        const Common::UUID uuid = *selected;
        const auto         ref =
             m_Workspace.ActiveScene() ? m_Workspace.ActiveScene()->FindEntityByID( uuid ) : std::nullopt;
        if ( !ref )
            return Common::MakeFormattedError<Result>( "the selected entity {} is not in the scene",
                                                       static_cast<uint64_t>( uuid ) );
        const ECS::Entity entity = ref->get();
        if ( !entity.HasComponent<ECS::TransformComponent>() )
            return Common::MakeFormattedError<Result>( "the selected entity {} has no transform",
                                                       static_cast<uint64_t>( uuid ) );
        const auto& tc = entity.GetComponent<ECS::TransformComponent>();
        return Common::MakeSuccess(
             Result{ uuid, Core::SelectionTransform{ tc.GetTranslation(), tc.GetRotation(), tc.GetScale() } } );
    }

    Control::Response ControlService::SetViewportCameraProperty( const Control::Request& request )
    {
        const auto which = ValidateViewportCameraWrite( request.Property, request.Value );
        if ( !which )
            return Control::Response::Failure( request.Id, which.GetError() );

        // The viewport's "Validate GPU Culling" checkbox: the user's DebugView, pushed to the renderer each frame.
        if ( which.GetValue() == ViewportCameraWrite::ValidateGpuCulling )
        {
            EditorPreferences::Get().DebugView.ValidateGpuCulling = request.Value[0] != 0.0f;
            return Control::Response::Success( request.Id );
        }
        // [vg_refused_fallback]: every cluster cut refused, the CPU walk draws the VG primitives.
        if ( which.GetValue() == ViewportCameraWrite::ForceVgCutRefusal )
        {
            EditorPreferences::Get().DebugView.ForceVirtualGeometryCutRefusal = request.Value[0] != 0.0f;
            return Control::Response::Success( request.Id );
        }
        // [vg_refused_fallback], post cut: the post cluster cut refused before the main cut, which then holds
        // nothing back.
        if ( which.GetValue() == ViewportCameraWrite::ForceVgPostCutRefusal )
        {
            EditorPreferences::Get().DebugView.ForceVirtualGeometryPostCutRefusal = request.Value[0] != 0.0f;
            return Control::Response::Success( request.Id );
        }

        ::Desert::Core::EditorCamera* camera = m_Workspace.ActiveEditorCamera();

        // The turn belongs to the editor camera alone: a Play view is the game's, and turning it from here
        // would be a second driver of the gameplay camera.
        if ( which.GetValue() == ViewportCameraWrite::Glide )
        {
            if ( camera == nullptr )
                return Control::Response::Failure( request.Id, NoEditorCameraReason() );
            m_CameraDrive.GlideCmPerFrame = request.Value[0];
            return Control::Response::Success( request.Id );
        }
        if ( which.GetValue() == ViewportCameraWrite::Spin )
        {
            if ( camera == nullptr )
                return Control::Response::Failure( request.Id, NoEditorCameraReason() );
            m_CameraDrive.SpinDegreesPerFrame = request.Value[0];
            return Control::Response::Success( request.Id );
        }
        if ( which.GetValue() == ViewportCameraWrite::Tilt )
        {
            if ( camera == nullptr )
                return Control::Response::Failure( request.Id, NoEditorCameraReason() );
            m_CameraDrive.TiltDegreesPerFrame = request.Value[0];
            return Control::Response::Success( request.Id );
        }

        if ( camera == nullptr )
        {
            if ( m_Workspace.ActiveScene() && m_Play.InPlayMode() )
            {
                const auto written =
                     WritePlayViewCamera( *m_Workspace.ActiveScene(), which.GetValue(), request.Value );
                if ( !written )
                    return Control::Response::Failure( request.Id, written.GetError() );
                return Control::Response::Success( request.Id );
            }
            return Control::Response::Failure( request.Id, NoEditorCameraReason() );
        }

        // The lens, through the same setter the viewport's FOV slider calls.
        if ( which.GetValue() == ViewportCameraWrite::FOV )
        {
            camera->SetFOV( request.Value[0] );
            return Control::Response::Success( request.Id );
        }

        // THE OTHER HALF OF THE POSE IS READ BACK FROM THE CAMERA, not remembered here. A client that sets
        // only the direction means "look that way from where you are", and a copy of the position kept on
        // this side would be the second answer to where the camera is — wrong the first time a person
        // dragged it.
        const glm::vec3 position = ( which.GetValue() == ViewportCameraWrite::Position )
                                        ? glm::vec3( request.Value[0], request.Value[1], request.Value[2] )
                                        : camera->GetPosition();
        const glm::vec3 forward  = ( which.GetValue() == ViewportCameraWrite::Direction )
                                        ? glm::vec3( request.Value[0], request.Value[1], request.Value[2] )
                                        : camera->GetDirection();

        PlaceEditorCamera( *camera, position, forward );
        CutViewsOf( *camera );

        // INPUT IS NOT DISABLED, and the difference from the capture path is deliberate. `--shot` turns it
        // off because nothing may nudge the camera between the placement and the readback, and there is no
        // one at the keyboard anyway. A channel client may well be driving an editor a person is also
        // sitting at, and taking their camera away for the rest of the session would be a side effect they
        // never asked for and could not undo. The ordering guarantee already covers the capture case: the
        // reply is released only after a frame rendered from this pose.
        return Control::Response::Success( request.Id );
    }

    bool ControlService::WindowShotPending() const
    {
        return m_ControlInFlight && m_ControlInFlight->Operation == Control::Op::ShotWindow;
    }

    void ControlService::RecordWindowCaptureIfDue()
    {
        // THE CAPTURE IS RECORDED WHILE THE FRAME IS STILL BEING BUILT, and that is not an optimisation.
        //
        // A swapchain image may only be touched between its acquire and its present. The first version of
        // this read it back after the present, in OnFramePresented, and the picture was correct — which is
        // exactly what made it dangerous. Only the validation layer objected: "vkQueueSubmit(): performs a
        // layout transition on presentable VkImage, but the image has not been acquired from
        // VkSwapchainKHR". A capture that quietly breaks the frame loop it was taken to document is worth
        // less than no capture.
        //
        // So the editor asks the gate, before the submit, whether THIS frame is the one the reply waits
        // for — the same question, on the same inputs, that OnFramePresented will answer afterwards.
        //
        // The answer is given here, on the game thread; the copy is recorded on the render task. The swapchain
        // image is acquired late, by the interface graph's back-buffer import (PRESENT-COST-2), so the copy
        // goes into a job of this frame queued behind the interface's draw and ahead of its submit and present
        // (ViewportCapture::RecordWindowCapture).
        if ( !m_ControlInFlight || m_ControlInFlight->Operation != Control::Op::ShotWindow )
            return;
        // THE EFFECT WAIT AND NOT THE READINESS ONE. A shot parked behind the readiness gate has not been
        // taken yet — its `run`-like half is precisely this capture — so recording on the frame that
        // merely proves the editor came up would photograph the boot instead of the thing asked for, and
        // it would still be released as the answer to the request. The gate's two subjects are what keep
        // "the editor is ready" and "the command has landed" from being read as one fact.
        if ( m_ControlGate.Holding() != Control::GateSubject::Effect )
            return;
        // EXPECTED, NOT KNOWN: the entries only the frame itself decides (kDecidedByTheFrame) are written at its
        // announcement, so the live census holds an EARLIER frame's - a frame expected unsettled by them can be
        // judged settled. Those are left out here; the judgement holds a frame without its copy as unsettled
        // (PendingWork::WindowCapture), and a copy that is not the answer is released at its announcement.
        Control::EditorQuiescence beforeTheFrame = m_FrameQuiescence;
        for ( const Control::PendingWork work : kDecidedByTheFrame )
            beforeTheFrame.Set( work, false );
        if ( !m_ControlGate.WouldDischarge( m_FrameIndex, beforeTheFrame ) )
            return;

        // BEHIND THE INTERFACE, ON THE RENDER TASK. The swapchain image is acquired late, by the interface graph's
        // back-buffer import (VulkanImGui::RecordInterface, PRESENT-COST-2), and that graph runs on the render
        // task (VulkanImGui::End enqueues it, TICK-JOB-SPLIT-1); recorded here on the game thread, the copy found
        // no acquired image and every `shot.window` was refused. Jobs run in enqueue order, so this one runs
        // after this frame's interface and before its submit and present (UE: the screenshot request is served
        // on the render thread, after the back buffer is drawn). BeginWindowPng joins the task before it reads.
        ::Desert::Engine::RenderTask::Get().Enqueue( "Window capture",
                                                     [this, frame = m_FrameIndex]() -> Common::BoolResultStr
                                                     {
                                                         m_Capture.RecordWindowCapture( frame );
                                                         return BOOLSUCCESS;
                                                     } );
    }

    void ControlService::Close()
    {
        // The socket goes, and its file with it. A leftover path is not harmless: the next editor
        // to be given it PROBES what is there, and while a dead one only costs a log line, leaving the
        // file behind on every exit would train everybody to ignore that line.
        //
        // A request still in flight is abandoned rather than answered — the frame that would have proved
        // it is never going to be drawn, and a reply promising otherwise is exactly the lie this channel
        // is built to prevent. The client sees the connection close, which is the truth.
        if ( m_ControlInFlight )
        {
            LOG_WARN( "[Control] the editor is closing with a '{}' still in flight; it is abandoned rather "
                      "than answered, because the frame that would have proved it will not be drawn.",
                      m_ControlInFlight->Group.empty() ? "request" : m_ControlInFlight->Label );
        }
        // A window PNG still being written holds the swap chain and a capture ticket on it. Drained here, at the
        // layer's detach, so the ticket goes back to the swap chain and the last reference to it is the window's:
        // the surface then dies with its window, ahead of glfwDestroyWindow, never after it on a worker's release.
        if ( m_ShotWrite )
        {
            const std::string error = m_Capture.FinishWindowPng( m_ShotWrite->Write );
            if ( !error.empty() )
            {
                LOG_WARN( "[Control] the editor is closing; shot {}'s window PNG was not written: {}",
                          m_ShotWrite->Id, error );
            }
            else
            {
                LOG_INFO(
                     "[Control] the editor is closing; shot {}'s window PNG is written, its reply is not sent.",
                     m_ShotWrite->Id );
            }
            m_ShotWrite.reset();
        }
        m_ControlGate.Disarm();
        m_ControlSocket.Close();
    }
    // `shot.viewport --hdr`: the PNG's linear twin, <path without .png>.pfm, in absolute radiance. False with the
    // reason logged; the shot then fails like an unwritten PNG.
    bool ControlService::WriteViewportPfmBeside( const std::string& pngPath )
    {
        const std::string pfmPath = std::filesystem::path( pngPath ).replace_extension( ".pfm" ).string();
        if ( const auto written = m_Capture.WriteViewportPfm( pfmPath ); !written.IsSuccess() )
        {
            LOG_ERROR( "[Shot] {} not written: {}", pfmPath, written.GetError() );
            return false;
        }
        return true;
    }

    // THE MEASURE (NG-MEASURE): one frame is a function of the scene and the step count alone. On: every view of the
    // open scene freezes its per-frame sequences (SceneRenderer::SetFrameDeterminism) and drops its world caches
    // and history (ReleaseWorldResources), GPU timing is on, and from here the world, the camera and the history
    // move only inside `frames N`; a frame between steps is not built (MeasureHoldsFrame). Off restores the
    // sequences and the GPU timing the editor had. A view opened while the measure is on is not frozen.
    Control::Response ControlService::SetMeasure( const Control::Request& request )
    {
        using ::Common::Profiling::Profiler;
        Profiler& profiler = Profiler::Get();
        if ( request.MeasureOn && !profiler.GetGpuSink() )
            return Control::Response::Failure(
                 request.Id, "the measure times the GPU per system, and this device reports no GPU timestamps." );
        const auto& scene = m_Workspace.ActiveScene();
        if ( !scene )
            return Control::Response::Failure( request.Id, "no open scene to measure." );
        // Every `measure on` freezes and resets every view of the scene active NOW (a scene opened since the last
        // one is covered too); `off` acts only on a measure that is on.
        if ( request.MeasureOn || m_Measure )
        {
            if ( request.MeasureOn && !m_Measure )
                m_MeasureGpuBefore = { profiler.GpuEnabled(), profiler.GpuPassScopes() };
            const bool gpu    = request.MeasureOn || m_MeasureGpuBefore.first;
            const bool scopes = request.MeasureOn || m_MeasureGpuBefore.second;
            ::Desert::Engine::RenderTask::Get().AfterJoin(
                 [gpu, scopes]
                 {
                     Profiler& timing       = Profiler::Get();
                     timing.GpuEnabled()    = gpu;
                     timing.GpuPassScopes() = scopes;
                 } );
            const Graphic::FrameDeterminism determinism =
                 request.MeasureOn ? Graphic::FrameDeterminism{ true, 0 } : Graphic::FrameDeterminism{};
            for ( size_t view = 0; view < scene->GetViewCount(); ++view )
            {
                Graphic::SceneRenderer* renderer = scene->GetViewRenderer( view );
                if ( renderer == nullptr )
                    continue;
                renderer->SetFrameDeterminism( determinism );
                if ( request.MeasureOn )
                    renderer->ReleaseWorldResources();
            }
            m_Measure               = request.MeasureOn;
            // MEM-BUDGET2 D2: the streamer blocks from `measure on` to `measure off` (StreamingBlock), so the
            // textures ReleaseWorldResources dropped above are streamed back whole before the next frame draws,
            // and a dump between two `frames` steps never reads a streamer in mid re-read.
            if ( !m_Measure )
                m_MeasureStreaming.reset();
            else if ( !m_MeasureStreaming )
                m_MeasureStreaming.emplace( *Runtime::ResourceRegistry::GetTextureService(), m_StreamingHolders );
            m_MeasureSettling = false;
            m_MeasureSettlingFrames = 0;
            LOG_INFO( "[Control] measure {} ({} view(s))", m_Measure ? "on" : "off", scene->GetViewCount() );
        }
        rfl::Generic::Object payload;
        payload["measure"] = rfl::Generic( std::string( m_Measure ? "on" : "off" ) );
        return Control::Response::Success( request.Id, std::move( payload ) );
    }
} // namespace Desert::Editor
