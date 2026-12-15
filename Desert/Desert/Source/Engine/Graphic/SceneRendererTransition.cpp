// THE VIEW'S METHOD TRANSITION (MEM-BUDGET4 D1, D4, D7): BeginScene's game-thread step that gives back what the
// frame's resolved methods do not read, destroys it at once and then makes the GI caches the frame reads. Apart
// from SceneRendererFrameDeferred.cpp, which records the frame; nothing here runs in a view task.
#include <Engine/Graphic/SceneRendererImpl.hpp>
#include <Engine/Graphic/SceneRendererBetweenRecordings.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Graphic/API/UnreadRelease.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracer.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Memory/HostHeap.hpp>

#include <cstdint>
#include <memory>
#include <string_view>

namespace Desert::Graphic
{
    void SceneRendererImpl::ReleaseUnread()
    {
        // THE VIEW'S STATE LIVES WHILE ITS FRAMES READ IT (MEM-BUDGET2 D17, MEM-BUDGET4 D1/D4; UE: Lumen's view state
        // is dropped when the view stops running Lumen, then FlushRenderingCommands and the pending deletes).
        // Called from BeginScene once this frame's methods are resolved and before anything of the frame is made:
        // a path-traced frame reads none of the GI caches nor the raster shadows (its paths trace the sun through
        // the TLAS); any other reads what RadianceCacheRuns and its gather say, and none of the path tracer's
        // targets. Through the deferred queue the dropped objects stayed resident framesInFlight frames beside
        // what the new state made; ReleaseUnreadNow destroys them before this frame records. A frame that lowers
        // PathTraced later (LowerPathTracingForFrame) makes its shadow targets again; nothing here waits on it.
        const bool                pathTraced          = PathTraced( m_RenderMethods );
        const bool                cacheRuns           = !pathTraced && RadianceCacheRuns();
        const bool                probesRun           = cacheRuns && m_GIPipeline.ScreenProbes;
        const bool                fieldRuns           = cacheRuns && !m_GIPipeline.ScreenProbes;
        const bool                dropCache           = !cacheRuns && m_RadianceCache != nullptr;
        const bool                dropScreenProbes    = !probesRun && m_ScreenProbeGather != nullptr;
        const bool                dropIrradianceField = !fieldRuns && m_IrradianceFieldGather != nullptr;
        System::MeshRenderer*     mesh                = m_Systems.Mesh.get();
        System::PathTracer*       pathTracer          = m_Systems.PathTracer.get();
        const bool                dropVirtualShadows  = pathTraced && m_VirtualShadowMap.HoldsTargets();
        const bool                dropCascades        = pathTraced && mesh != nullptr && mesh->HoldsCascadeMaps();
        const bool                dropPathTracer = !pathTraced && pathTracer != nullptr && pathTracer->HoldsTargets();
        const bool                dropGI         = dropCache || dropScreenProbes || dropIrradianceField;
        const bool                dropShadows    = dropVirtualShadows || dropCascades;
        if ( dropGI || dropShadows || dropPathTracer )
            ReleaseNow( dropCache, dropScreenProbes, dropIrradianceField, dropVirtualShadows, dropCascades,
                        dropPathTracer );
        MakeReadGICaches();
    }

    void SceneRendererImpl::ReleaseNow( const bool dropCache, const bool dropScreenProbes,
                                        const bool dropIrradianceField, const bool dropVirtualShadows,
                                        const bool dropCascades, const bool dropPathTracer )
    {
        System::MeshRenderer* mesh       = m_Systems.Mesh.get();
        System::PathTracer*   pathTracer = m_Systems.PathTracer.get();
        // What is released below is what this view's job reads: no job runs past the join.
        ::Desert::Engine::RenderTask::Get().JoinOnGameThread();
        // Each owner's bytes: what its release queued for destruction (the owed sum's growth across it).
        uint64_t   giBytes = 0, shadowBytes = 0, pathTracerBytes = 0;
        const auto queuedBy = []( const auto& release )
        {
            const uint64_t before = ReadAllocatorTotals().Owed;
            release();
            const uint64_t after = ReadAllocatorTotals().Owed;
            return after > before ? after - before : uint64_t{ 0 };
        };
        const UnreadRelease released = ReleaseUnreadNow(
             [&]
             {
                 giBytes = queuedBy(
                      [&]
                      {
                          if ( dropCache )
                              m_RadianceCache.reset();
                          if ( dropScreenProbes )
                              m_ScreenProbeGather.reset();
                          if ( dropIrradianceField )
                              m_IrradianceFieldGather.reset();
                      } );
                 shadowBytes = queuedBy(
                      [&]
                      {
                          if ( dropVirtualShadows )
                              m_VirtualShadowMap.ReleaseTargets();
                          if ( dropCascades )
                              mesh->ReleaseCascadeMaps();
                      } );
                 pathTracerBytes = queuedBy(
                      [&]
                      {
                          if ( dropPathTracer )
                              pathTracer->ReleaseTargets();
                      } );
             } );
        const uint64_t   trim = Common::Memory::TrimHostHeap( Common::JobSystem::Get() );
        constexpr double MB   = 1024.0 * 1024.0;
        LOG_INFO( "[SceneRenderer] {}: transition released, no longer read: gi {:.1f} MB{}{}{}, shadows {:.1f} MB{}{}, "
                  "path tracer {:.1f} MB; owed {:.1f} -> {:.1f} MB ({} destroyed), host heap trim #{}",
                  m_ViewResources.GetName(), static_cast<double>( giBytes ) / MB, dropCache ? " (radiance cache)" : "",
                  dropScreenProbes ? " (screen probes)" : "", dropIrradianceField ? " (irradiance field)" : "",
                  static_cast<double>( shadowBytes ) / MB, dropVirtualShadows ? " (virtual pages)" : "",
                  dropCascades ? " (cascades)" : "", static_cast<double>( pathTracerBytes ) / MB,
                  static_cast<double>( released.OwedBefore ) / MB, static_cast<double>( released.OwedAfter ) / MB,
                  released.Destroyed, trim );
    }

    void SceneRendererImpl::TrimAndLogRelease( const std::string_view what, const UnreadRelease& released )
    {
        const uint64_t   trim = Common::Memory::TrimHostHeap( Common::JobSystem::Get() );
        constexpr double MB   = 1024.0 * 1024.0;
        LOG_INFO( "[SceneRenderer] {}: {} released; owed {:.1f} -> {:.1f} MB ({} destroyed), host heap trim #{}",
                  m_ViewResources.GetName(), what, static_cast<double>( released.OwedBefore ) / MB,
                  static_cast<double>( released.OwedAfter ) / MB, released.Destroyed, trim );
    }

    void SceneRendererImpl::MakeReadGICaches()
    {
        // On the game thread, after ReleaseUnread gave back what the old methods held: the view task reads the
        // caches (AddFrameTracedGIUpdate) and the profiler's getters read them here, between frames.
        if ( PathTraced( m_RenderMethods ) || !RadianceCacheRuns() )
            return;
        if ( !m_RadianceCache )
        {
            auto cache = std::make_unique<GlobalIllumination::WorldRadianceCache>();
            if ( const auto initialized = cache->Initialize(); !initialized )
            {
                RefuseProgramMethods( GlobalIllumination::kCacheGIMethods, "RadianceCache",
                                      initialized.GetError() );
                return;
            }
            m_RadianceCache = std::move( cache );
        }
        if ( m_GIPipeline.ScreenProbes && !m_ScreenProbeGather )
        {
            auto gather = std::make_unique<GlobalIllumination::ScreenProbeGather>();
            if ( const auto initialized = gather->Initialize(); !initialized )
            {
                RefuseProgramMethods( GlobalIllumination::kScreenProbeGIMethods, "ScreenProbes",
                                      initialized.GetError() );
                return;
            }
            m_ScreenProbeGather = std::move( gather );
        }
        if ( !m_GIPipeline.ScreenProbes && !m_IrradianceFieldGather )
        {
            auto gather = std::make_unique<GlobalIllumination::IrradianceFieldGather>();
            if ( const auto initialized = gather->Initialize(); !initialized )
            {
                RefuseProgramMethods( GlobalIllumination::kIrradianceFieldGIMethods, "IrradianceField",
                                      initialized.GetError() );
                return;
            }
            m_IrradianceFieldGather = std::move( gather );
        }
    }

    void SceneRendererImpl::ResetTemporalHistory()
    {
        BetweenRecordings(
             [this]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::ResetTemporalHistory" );
                 // In registration order, as RebindScene walks them.
                 for ( IRenderSystem* const system : m_RenderSystemOrder )
                     system->OnTemporalHistoryReset();
                 // The view's own history (previous matrices, history textures, motion records) resets with the
                 // next frame: an explicit camera cut (ViewInputs::CameraCut), consumed by the BeginFrame that
                 // succeeds.
                 m_CameraCutPending = true;
                 LOG_INFO( "[SceneRenderer] {}: temporal history reset over {} render system(s).",
                           m_ViewResources.GetName(), m_RenderSystemOrder.size() );
             } );
    }
} // namespace Desert::Graphic
