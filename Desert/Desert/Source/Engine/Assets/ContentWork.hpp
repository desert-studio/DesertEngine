#pragma once

// LOAD-POPIN contract (rewrites the inline ContentWorkNow). Committed before any package starts; edited by none.
//
// WHAT "THE WORLD IS RESIDENT" MEANS, ONE DEFINITION FOR BOTH HOSTS (UE: FlushAsyncLoading, then
// IStreamingManager::BlockTillAllRequestsFinished, then FlushRenderingCommands before the movie player's
// LoadingIsDone). ContentGate opens on two quiet ticks of ContentWorkNow(); the editor's reveal (EditorStartup,
// EditorLayer) reads the same parts and keeps no check of its own. The work is:
//   Reads              asset reads on workers (AsyncAssetLoader::Outstanding)
//   EnginePipelines    PipelineBuilds::Pending( Engine )
//   MaterialPipelines  PipelineBuilds::Pending( Material ) - a material drawn with the default surface, or a
//                      `.VirtualGeometry` cell compiling, is a world not yet shown as authored (AL1-12 is
//                      reversed: the cover - the movie or the loading screen - now hides the compile)
//   TextureMoves       TextureService::PendingMoves(): cooks in flight + raises its last scan listed
//                      (WantedFirstMip above ResidentFirstMip, under the pool's fit) not yet committed
//   ReflectionFill     1 while the scene's reflection captures have a first fill pending, else 0
// Outstanding is their sum; Started is the monotonic sum of every source's begun count, so ContentGate's two
// conditions (nothing outstanding, nothing new started for kQuietFramesToOpen ticks) keep their meaning.
//
// ContentCountersNow() are monotonic totals a host snapshots at the reveal and kWatchAfterRevealMs later: their
// differences are the boot report's *-after-reveal keys.

#include <Engine/Assets/AsyncAssetLoader.hpp>

#include <cstddef>
#include <cstdint>
#include <string>

namespace Desert::Core
{
    class Scene;
} // namespace Desert::Core

namespace Desert::Assets
{
    struct ContentWork
    {
        size_t   Outstanding = 0; ///< the sum of the parts below
        uint64_t Started     = 0; ///< monotonic

        size_t Reads             = 0;
        size_t EnginePipelines   = 0;
        size_t MaterialPipelines = 0;
        size_t TextureMoves      = 0;
        size_t ReflectionFill    = 0;
    };

    /// Main thread. @p scene may be null (no world yet: ReflectionFill is 0).
    [[nodiscard]] ContentWork ContentWorkNow( const Core::Scene* scene );

    /// "reads 3, engine pipelines 0, material pipelines 12, texture moves 48, reflection fill 1" - the census
    /// line ContentGate's users log when the gate opens and once per second while it waits.
    [[nodiscard]] std::string ContentWorkCensus( const ContentWork& work );

    struct ContentCounters
    {
        uint64_t AssetReads        = 0; ///< AsyncAssetLoader::StartedCount
        uint64_t MipRaises         = 0; ///< TextureService::RaisesBegun (each "[TextureStreaming] ... reads mip")
        uint64_t InFrameSyncLoads  = 0; ///< SyncLoadLedger::InFrameLoads
        uint64_t MaterialPipelines = 0; ///< PipelineBuilds::Started( Material )
    };

    /// Main thread.
    [[nodiscard]] ContentCounters ContentCountersNow();

    // WHAT A LOADING SCREEN SAYS WHILE THE GATE WAITS (LOAD-SHOW) - the one producer of the line both the splash
    // and the editor's scene-open overlay draw, so they cannot count differently. Counted from the loader's own
    // counters since @p finishedBefore (`LoadProgress::Finished` taken just before the scene load asked for
    // anything). The item is the read a worker began last, "Mesh SM_Wall_A.demesh"; once the reads are done the
    // first other part still outstanding is named instead ("Texture mips: 48 streaming", "Material pipelines:
    // 12 compiling", "Engine pipelines: 3 compiling", "Reflection captures: first fill").
    struct ContentProgressLine
    {
        size_t      Done  = 0;
        size_t      Total = 0;
        std::string Item;
    };

    [[nodiscard]] ContentProgressLine ContentProgressSince( const LoadProgress& now, uint64_t finishedBefore,
                                                            const ContentWork& work );

    /// Main thread.
    [[nodiscard]] ContentProgressLine ContentProgressNow( uint64_t finishedBefore, const Core::Scene* scene );
} // namespace Desert::Assets
