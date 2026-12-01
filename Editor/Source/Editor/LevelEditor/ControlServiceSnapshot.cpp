#include "Editor/LevelEditor/ControlService.hpp"

// ControlService::TakeEditorSnapshot: everything `state` reports, read off the editor's modules in one pass
// (split from ControlService.cpp by responsibility: the channel runs requests, this file describes the editor).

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
#include <Engine/Core/Serialize/WorldPartitionStreamingPerformance.hpp>
#include <Engine/ECS/System/PhysicsBodyLifetime.hpp>
#include <format>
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

namespace Desert::Editor
{
    Control::EditorSnapshot ControlService::TakeEditorSnapshot() const
    {
        Control::EditorSnapshot snapshot;

        snapshot.SceneName = m_Workspace.ActiveScene() ? m_Workspace.ActiveScene()->GetSceneName() : std::string();
        snapshot.SceneHasUnsavedChanges = m_SceneFiles.HasUnsavedChanges();
        snapshot.InPlayMode             = m_Play.InPlayMode();
        snapshot.SceneRenderDirty =
             m_Workspace.ActiveScene() ? m_Workspace.ActiveScene()->GetRenderStateDirtyCount() : 0;

        for ( const Common::UUID& uuid : Core::SelectionManager::GetSelection() )
        {
            Control::EntitySnapshot entity;
            entity.Uuid = uuid.ToString();
            if ( m_Workspace.ActiveScene() )
            {
                for ( const auto& candidate : m_Workspace.ActiveScene()->GetAllEntities() )
                {
                    if ( !candidate.HasComponent<ECS::UUIDComponent>() )
                        continue;
                    if ( candidate.GetComponent<ECS::UUIDComponent>().UUID != uuid )
                        continue;
                    if ( candidate.HasComponent<ECS::TagComponent>() )
                        entity.Tag = candidate.GetComponent<ECS::TagComponent>().Tag;
                    break;
                }
            }
            snapshot.Selection.push_back( std::move( entity ) );
        }

        // MOST RECENTLY USED ORDER, which is the order the well lists and Ctrl+Tab walks. Reporting the
        // storage order instead would be a second sequence for the same documents, and a client reading
        // it would predict a different answer from Ctrl+Tab than the editor gives.
        for ( const SubjectId& subject : m_Documents.Well().MostRecentOrder() )
        {
            const ISubjectDocument* document = m_Documents.Documents().Find( subject );
            if ( document == nullptr )
                continue;

            Control::DocumentSnapshot entry;
            entry.Name              = DocumentDisplayName( document->GetName() );
            entry.Type              = m_Documents.SubjectEditors().TypeName( subject );
            entry.Subject           = subject.ToString();
            entry.HoldsView         = document->HoldsView();
            entry.ClaimsView        = document->ClaimsView();
            entry.ViewForecastBytes = document->ViewForecastBytes();
            entry.Focused           = ( subject == m_Documents.FocusedDocument() );

            // The three states, asked of the document itself. Written out as words here rather than
            // exported as enums, because the wire is read by clients that have none of our headers.
            entry.EditModel =
                 ( document->GetEditModel() == ISubjectDocument::EditModel::Staged ) ? "staged" : "write-through";
            entry.HasUnappliedEdits = document->HasUnappliedEdits();
            switch ( document->GetDiskState() )
            {
                case ISubjectDocument::DiskState::Clean:
                    entry.DiskState = "clean";
                    break;
                case ISubjectDocument::DiskState::Dirty:
                    entry.DiskState = "dirty";
                    break;
                case ISubjectDocument::DiskState::Untracked:
                    // NOT "clean". A document that took no snapshot has no evidence about its file, and a
                    // client that read the two as one would report an unsaved edit as saved.
                    entry.DiskState = "untracked";
                    break;
            }

            snapshot.Documents.push_back( std::move( entry ) );
        }

        snapshot.DocumentWellOpen = m_Documents.Well().IsWindowOpen();
        for ( const ClosedDocument& closed : m_Documents.Well().RecentlyClosed() )
        {
            Control::ClosedDocumentSnapshot entry;
            entry.Name    = closed.DisplayName;
            entry.Type    = m_Documents.SubjectEditors().TypeName( closed.Subject );
            entry.Subject = closed.Subject.ToString();
            snapshot.RecentlyClosed.push_back( std::move( entry ) );
        }

        // TOOLS ONLY, and by construction: m_Panels is a PanelRegistry, which cannot hold a document.
        // A client reading this list is reading exactly what the View menu lists.
        for ( const auto& panel : m_Panels )
        {
            Control::PanelSnapshot entry;
            entry.Name = panel->GetName();
            if ( const auto hash = entry.Name.find( "##" ); hash != std::string::npos )
                entry.Name.erase( hash );
            entry.Visible    = panel->GetVisibility();
            entry.Pinned     = panel->Pinned();
            entry.Contextual = panel->IsContextual();
            entry.Relevant   = panel->IsRelevant();
            snapshot.Panels.push_back( std::move( entry ) );
        }

        {
            // The same reading and holdings a refusal is decided on (Graphic::ReadViewBudget), so the state a
            // client reads and the verdict the editor gives cannot disagree.
            const auto holdings = Graphic::SceneRenderer::LiveHoldings();
            snapshot.ViewsLive  = static_cast<uint32_t>( holdings.size() );
            for ( const Engine::ViewBudget::HeldView& view : holdings )
                snapshot.ViewBytes += view.Bytes;
            snapshot.PendingViewBytes                 = PendingViewBytes( m_Documents.Documents().Documents() );
            const Engine::ViewBudget::Reading reading = Graphic::ReadViewBudget();
            snapshot.BudgetBytes                      = reading.CeilingBytes;
            snapshot.UsageBytes                       = reading.UsageBytes;
            snapshot.IsmInstancesDrawn                = m_Workspace.PrimaryRenderer() != nullptr
                                                             ? m_Workspace.PrimaryRenderer()->GetIsmInstancesDrawn()
                                                             : 0u;
            const Graphic::GeometryPoolStats pool = Graphic::GeometryPool::Get().GetStats();
            snapshot.GeometryPoolBinds            = pool.Binds;
            snapshot.GeometryPoolMeshBinds        = pool.MeshBinds;
            if ( const auto* primary = m_Workspace.PrimaryRenderer(); primary != nullptr )
            {
                const Graphic::System::ForwardPrepassStats prepass = primary->GetForwardPrepassStats();
                {
                    using namespace Common::Scalability;
                    const Graphic::RenderMethods& methods = primary->GetRenderMethods();
                    snapshot.ShadowsRequested =
                         kShadowMethodNames[static_cast<std::size_t>( methods.Shadows.Requested )];
                    snapshot.ShadowsEffective =
                         kShadowMethodNames[static_cast<std::size_t>( methods.Shadows.Effective )];
                    snapshot.ShadowsVisibility =
                         methods.Shadows.Effective == ShadowMethod::Stochastic
                              ? kStochasticVisibilityNames[static_cast<std::size_t>( methods.Visibility )]
                              : std::string_view{};
                    snapshot.ShadowsSmrtSamplesLocal = primary->GetVirtualShadowQuality().SmrtSamplesPerRayLocal;
                    for ( const Graphic::StochasticLightMethod& light : primary->GetStochasticLightMethods() )
                        snapshot.ShadowsLights.push_back(
                             { .Source    = light.SourceId,
                               .Requested = std::string(
                                    kLightShadowMethodNames[static_cast<std::size_t>( light.Requested )] ),
                               .Effective = std::string(
                                    kStochasticVisibilityNames[static_cast<std::size_t>( light.Effective )] ) } );
                }
                snapshot.ForwardPrepass = { .Draws            = prepass.Draws,
                                            .Cells            = prepass.Cells,
                                            .GpuSections      = prepass.GpuSections,
                                            .DepthWriteInBase = prepass.DepthWriteInBase };
                const Graphic::ExposureReadout exposure       = primary->GetExposureReadout();
                snapshot.Exposure                             = { .Auto          = exposure.Auto,
                                                                  .AdaptedEV100  = exposure.AdaptedEV100,
                                                                  .MeasuredEV100 = exposure.MeasuredEV100,
                                                                  .Exposure      = exposure.Exposure,
                                                                  .LowPercent    = exposure.LowPercent,
                                                                  .HighPercent   = exposure.HighPercent };
                const Graphic::System::VsmPageStats& vsmPages = primary->GetVirtualShadowPageStats();
                snapshot.VsmPagesDrawn                        = vsmPages.Drawn;
                snapshot.VsmPagesStaticRedrawn                = vsmPages.StaticRedrawn;
                snapshot.VsmPagesMovableRedrawn               = vsmPages.MovableRedrawn;
                snapshot.VsmPagesOverflow                     = vsmPages.Overflow;
                for ( const Graphic::System::VsmLocalLightStats& light : primary->GetVirtualShadowLocalStats() )
                    snapshot.VsmLocalLights.push_back( { .Source    = light.SourceId,
                                                         .Views     = light.Views,
                                                         .Requested = light.Requested,
                                                         .Rendered  = light.Rendered,
                                                         .Cached    = light.Cached,
                                                         .Coarse    = light.Coarse,
                                                         .Receivers = light.Receivers } );
            }
            // GpuDriven::MeshPass order (DrawCounters.hpp kCountedMeshPasses), named by MeshPassStateName.
            static_assert( Graphic::kCountedMeshPasses == Graphic::GpuDriven::kMeshPassCount );
            const Graphic::GpuDriven::DrawCommandCache* const cache =
                 m_Workspace.PrimaryRenderer() != nullptr ? m_Workspace.PrimaryRenderer()->GetDrawCommandCache()
                                                          : nullptr;
            snapshot.MeshPasses.clear();
            for ( uint32_t pass = 0; pass < Graphic::kCountedMeshPasses; ++pass )
            {
                const Graphic::MeshPassDrawCounters counted = Graphic::DrawCounter::LastFrameMeshPass( pass );
                Control::MeshPassDrawSnapshot       item{ .Name          = Graphic::GpuDriven::MeshPassStateName(
                                                               static_cast<Graphic::GpuDriven::MeshPass>( pass ) ),
                                                          .CpuDraws      = counted.CpuDraws,
                                                          .IndirectCalls = counted.IndirectCalls,
                                                          .BinsIssued    = counted.BinsIssued };
                if ( cache != nullptr )
                {
                    const Graphic::GpuDriven::PassDrawTable& table =
                         cache->Pass( static_cast<Graphic::GpuDriven::MeshPass>( pass ) );
                    item.CachedBins  = static_cast<uint32_t>( table.Bins.size() );
                    item.CachedSlots = static_cast<uint32_t>( table.DrawSlots.size() );
                    for ( uint32_t reason = 0; reason < Graphic::GpuDriven::kBinFallbackCount; ++reason )
                        if ( table.Fallbacks[reason] > 0u )
                            item.CpuFallbacks.emplace_back(
                                 Graphic::GpuDriven::BinFallbackName(
                                      static_cast<Graphic::GpuDriven::BinFallback>( reason ) ),
                                 table.Fallbacks[reason] );
                }
                snapshot.MeshPasses.push_back( std::move( item ) );
            }
            snapshot.DrawBinViews.clear();
            if ( m_Workspace.PrimaryRenderer() != nullptr )
                for ( const Graphic::GpuDriven::CullPhaseViewCount& view :
                      m_Workspace.PrimaryRenderer()->GetDrawBinPhaseCounts() )
                    snapshot.DrawBinViews.push_back(
                         Control::DrawBinViewSnapshot{ .Name        = view.Name,
                                                       .Phase1      = view.Phase1,
                                                       .Phase2      = view.Phase2,
                                                       .Occluded    = view.Occluded,
                                                       .Phase2Total = view.Phase2Total } );
            snapshot.VirtualGeometry = {};
            if ( m_Workspace.PrimaryRenderer() != nullptr )
            {
                const Graphic::SceneRenderer::VirtualGeometryCounts vg =
                     m_Workspace.PrimaryRenderer()->GetVirtualGeometryCounts();
                snapshot.VirtualGeometry =
                     Control::VirtualGeometrySnapshot{ .Instances            = vg.Instances,
                                                       .ClustersVisible      = vg.ClustersVisible,
                                                       .ClustersDrawn        = vg.ClustersDrawn,
                                                       .ShadowClustersDrawn  = vg.ShadowClustersDrawn,
                                                       .VsmClustersDrawn     = vg.VsmClustersDrawn,
                                                       .VsmRefusedGroups     = vg.VsmRefusedGroups,
                                                       .VsmFallbackSubmeshes = vg.VsmFallbackSubmeshes,
                                                       .Overflow             = vg.Overflow,
                                                       .OccludedClusters     = vg.OccludedClusters,
                                                       .BinnedVgInstances    = vg.BinnedVgInstances,
                                                       .HwClusters           = vg.HwClusters,
                                                       .SwClusters           = vg.SwClusters };
            }
            // The scene-owned GI pools: one per live scene that brought each up, never one per view.
            for ( const ::Desert::Core::Scene* scene : ::Desert::Core::Scene::LiveScenes() )
            {
                ++snapshot.Scenes;
                // A scene made without renderer state (no SceneRenderState maker ran for it) owns no GI pool;
                // it is named, not dereferenced, as EditorStartup::ReflectionCapturesFilling checks the same.
                if ( scene->GetRenderState() == nullptr )
                {
                    LOG_ERROR( "[Control] scene '{}' has no renderer state - its GI pools are not counted",
                               scene->GetSceneName() );
                    continue;
                }
                Graphic::SceneRenderState& renderState = Graphic::RenderStateOf( *scene );
                const Graphic::DistanceField::DistanceFieldSceneData& fields = renderState.GetDistanceFields();
                if ( fields.GetBrickAtlas() != nullptr )
                    ++snapshot.DistanceFieldPools;
                // One R8 voxel is one byte: the atlas's bricks times a brick's voxels are its bytes.
                snapshot.DistanceFieldAtlasBytes += static_cast<uint64_t>( fields.GetStats().CapacityBricks ) *
                                                    ::Desert::Assets::kDistanceFieldBrickVoxels;
                if ( renderState.GetSurfaceCache().IsConfigured() )
                    ++snapshot.SurfaceCaches;
            }
        }

        // The effects of every live scene, from the world's one debug answer (VFXWorld::GetDebugStats - what the
        // Particle Debugger and the viewport overview draw); no readback of its own.
        for ( const ::Desert::Core::Scene* scene : ::Desert::Core::Scene::LiveScenes() )
        {
            const VFX::VFXDebugStats stats = ::Desert::VFX::VFXWorld::Of( *scene ).GetDebugStats();
            if ( stats.Systems.empty() )
                continue;
            Control::VFXSceneSnapshot& out = snapshot.Vfx.emplace_back();
            out.Scene                      = scene->GetSceneName();
            out.Active                     = m_Workspace.ActiveScene().get() == scene;
            out.TickSerial                 = stats.TickSerial;
            out.Step                       = stats.Step;
            out.Frozen                     = stats.Frozen;
            out.GpuCounts                  = stats.GpuCounts;
            for ( const VFX::VFXSystemDebugStats& system : stats.Systems )
            {
                Control::VFXSystemSnapshot& row = out.Systems.emplace_back();
                row.EntityUuid                  = system.EntityUuid;
                const auto  entity              = static_cast<entt::entity>( system.EntityId );
                const auto& registry            = scene->GetRegistry();
                if ( registry.valid( entity ) )
                    if ( const ECS::TagComponent* tag = registry.try_get<ECS::TagComponent>( entity ) )
                        row.Entity = tag->Tag;
                for ( const VFX::VFXEmitterDebugStats& e : system.Emitters )
                    row.Emitters.push_back( Control::VFXEmitterSnapshot{ .Emitter   = e.Emitter,
                                                                         .Name      = e.Name,
                                                                         .Runs      = e.Runs,
                                                                         .Capacity  = e.Capacity,
                                                                         .Steps     = e.Steps,
                                                                         .Spawned   = e.Spawned,
                                                                         .NextId    = e.NextId,
                                                                         .GpuRead   = e.GpuRead,
                                                                         .Alive     = e.Alive,
                                                                         .Free      = e.Free,
                                                                         .FramesOld = e.FramesOld,
                                                                         .Events    = e.Events } );
            }
        }

        {
            // The NN layer's device facts and kernel path (Engine::GpuCapabilities::Neural), as chosen at
            // start-up.
            const Engine::GpuCapabilities& capabilities = EngineContext::GetInstance().GetCapabilities();
            const Engine::NeuralComputeCaps&  neural       = capabilities.Neural;
            Control::DeviceSnapshot&          device       = snapshot.Device;
            device.Name                                    = capabilities.Name;
            device.NnPath                                  = Engine::NeuralKernelPathName( neural.Path );
            device.NnTile                                  = neural.Path == Engine::NeuralKernelPath::CoopMatFp16
                                                                  ? Engine::FormatCooperativeMatrixShape( neural.Tile )
                                                                  : std::string{};
            device.NnReason                                = neural.Reason;
            device.NnLastCheck                             = m_NnLastCheck;
            device.NnShaderFloat16                         = neural.ShaderFloat16;
            device.NnShaderInt8                            = neural.ShaderInt8;
            device.NnStorageBuffer16BitAccess              = neural.StorageBuffer16BitAccess;
            device.NnStorageBuffer8BitAccess               = neural.StorageBuffer8BitAccess;
            device.NnSubgroupSizeControl                   = neural.SubgroupSizeControl;
            device.NnCooperativeMatrix                     = neural.CooperativeMatrix;
            device.NnCooperativeMatrixCompute              = neural.CooperativeMatrixInCompute;
            device.NnMemoryModel                           = neural.MemoryModel;
            device.NnComputeRequiredSubgroupSize           = neural.ComputeSubgroupSizeRequirable;
            device.NnSubgroupSize                          = neural.SubgroupSize;
            device.NnMinSubgroupSize                       = neural.MinSubgroupSize;
            device.NnMaxSubgroupSize                       = neural.MaxSubgroupSize;
            device.NnMaxPushConstantsSize                  = neural.MaxPushConstantsSize;
            device.NnMaxComputeSharedMemorySize            = neural.MaxComputeSharedMemorySize;
            for ( const Engine::CooperativeMatrixShape& shape : neural.CooperativeMatrixShapes )
                device.NnCooperativeMatrixShapes.push_back( Engine::FormatCooperativeMatrixShape( shape ) );

            const Graphic::Denoise::OidnStatus oidn = Graphic::Denoise::OidnDenoiser::Status();
            device.OidnCreated                      = oidn.Created;
            device.OidnDevice                       = oidn.Device;
            device.OidnReason                       = oidn.Reason;
            device.OidnError                        = oidn.Error;
            device.OidnRuns                         = oidn.Runs;
            device.OidnLastPaths                    = oidn.LastPaths;
            device.OidnLastWidth                    = oidn.LastWidth;
            device.OidnLastHeight                   = oidn.LastHeight;
            device.OidnLastMilliseconds             = oidn.LastMilliseconds;

            // Ray tracing: the catalog's modes (what every RT consumer branches on), why rt is off, and what the
            // main viewport resolved to - its SceneRenderer's RenderMethods, the rows its overlay and the log
            // print.
            const Common::Scalability::CapabilityCatalog& catalog = capabilities.Catalog;
            const bool rtOffered = std::any_of( catalog.RayTracingModes.begin(), catalog.RayTracingModes.end(),
                                                []( Common::Scalability::RayTracingMode m )
                                                { return m != Common::Scalability::RayTracingMode::None; } );
            device.BufferDeviceAddress = capabilities.SupportsBufferDeviceAddress;
            device.Rt = rtOffered ? "on" : ( capabilities.RayTracingHidden ? "hidden" : "off" );
            for ( const Common::Scalability::RayTracingMode mode : catalog.RayTracingModes )
                device.RtModes.emplace_back(
                     Common::Scalability::kRayTracingModeNames[static_cast<std::size_t>( mode )] );
            device.PathTracingRefusal = std::string( Graphic::PathTracingRefusal( catalog ) );
            if ( const Graphic::SceneRenderer* renderer = m_Workspace.PrimaryRenderer() )
            {
                const Graphic::RenderMethods& methods = renderer->GetRenderMethods();
                device.MethodRows                     = Graphic::FormatRenderMethods( methods );
                device.PathTracingActive              = Graphic::PathTraced( methods );
                const auto name                       = []( const auto& names, const auto method )
                { return std::string( names[static_cast<std::size_t>( method )] ); };
                device.GIMethod =
                     name( Common::Scalability::kGIMethodNames, methods.GlobalIllumination.Effective );
                device.ReflectionsMethod =
                     name( Common::Scalability::kReflectionMethodNames, methods.Reflections.Effective );
                device.ShadowsMethod = name( Common::Scalability::kShadowMethodNames, methods.Shadows.Effective );
                const Graphic::SceneRenderer::EmissiveLightCounters emissive = renderer->GetEmissiveLightCounters();
                device.EmissiveGatherFullRebuilds = emissive.GatherFullRebuilds;
                device.EmissiveGatherMoves        = emissive.GatherMoves;
                device.EmissiveListFullRebuilds   = emissive.ListFullRebuilds;
                device.EmissiveListMoves          = emissive.ListMoves;
                device.EmissiveGpuFullRebuilds    = emissive.GpuFullRebuilds;
                device.EmissiveGpuMoves           = emissive.GpuMoves;
                device.EmissiveGpuMovesRetried    = emissive.GpuMovesRetried;
                device.TlasFullBuilds             = emissive.TlasFullBuilds;
                device.TlasUpdates                = emissive.TlasUpdates;
                device.TlasMovedRows              = emissive.TlasMovedRows;
            }
        }

        // The main view's neural radiance cache (System::PathTracer's read-back), absent = inactive.
        if ( const Graphic::SceneRenderer* renderer = m_Workspace.PrimaryRenderer() )
        {
            const auto status = renderer->GetRadianceCacheStatus();
            const auto name   = []( const Common::Scalability::PathTracingRadianceCacheMethod method ) {
                return std::string(
                     Common::Scalability::kPathTracingRadianceCacheNames[static_cast<size_t>( method )] );
            };
            snapshot.Nrc.Requested = name( status.Requested );
            snapshot.Nrc.Status    = name( status.Effective );
            snapshot.Nrc.Reason    = status.Reason;
            snapshot.Nrc.RetryOn   = status.RetryOn;
            snapshot.Nrc.Rebuilds  = status.Rebuilds;
            for ( const auto& stamp : status.ProgramGenerations )
                snapshot.Nrc.ProgramGenerations.emplace_back( stamp.Program, stamp.Generation );
            if ( const Engine::Neural::NrcStats* stats = renderer->GetRadianceCacheStats() )
            {
                Control::NrcSnapshot& nrc = snapshot.Nrc;
                nrc.Active                = stats->Active;
                nrc.KernelPath            = stats->KernelPath;
                nrc.TrainingSteps         = stats->TrainingSteps;
                nrc.TrainingSamples       = stats->TrainingSamples;
                nrc.TrainingPaths         = stats->TrainingPaths;
                nrc.SelfQueries           = stats->SelfQueries;
                nrc.RenderQueries         = stats->RenderQueries;
                nrc.QueryCapacity         = stats->QueryCapacity;
                nrc.QueryMemoryBytes      = stats->QueryMemoryBytes;
                nrc.TrainLoss             = stats->TrainLoss;
                nrc.FirstTrainLoss        = stats->FirstTrainLoss;
                nrc.LossHistory           = stats->LossHistory;
                nrc.Error                 = stats->Error;
            }
        }

        snapshot.LogInfoCount    = LogsPanel::InfoCount();
        snapshot.LogWarningCount = LogsPanel::WarningCount();
        snapshot.LogErrorCount   = LogsPanel::ErrorCount();
        snapshot.LogTail         = LogsPanel::Tail( 40 );

        // 07 §14.2's mode, so a window capture of the overlay can be read with a number beside it.
        {
            const auto& authoring     = Core::ActiveAuthoringContext();
            snapshot.Authoring.Mode   = Core::AuthoringModeName( authoring.Mode() );
            snapshot.Authoring.Holder = authoring.Holder().Describe();
            snapshot.Authoring.Entity =
                 authoring.Entity().IsNull() ? std::string() : authoring.Entity().ToString();
            snapshot.Authoring.SelectedBone = authoring.SelectedBoneIndex();
            snapshot.Authoring.SelectedControl =
                 authoring.SelectedControl() ? static_cast<int>( *authoring.SelectedControl() ) : -1;
            snapshot.Authoring.ShowBoneNames    = authoring.ShowBoneNames();
            snapshot.Authoring.PreviewsBindPose = authoring.PreviewsBindPose();
        }

        snapshot.UIKeyboard = Core::UIKeyboardHolderName( Core::UIPreview::Get().Keyboard );
        snapshot.Quiescence = m_FrameQuiescence;
        return snapshot;
    }
} // namespace Desert::Editor
