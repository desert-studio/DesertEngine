#pragma once

#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// Graphics pipelines whose driver compile is running on the JobSystem (PSO1; the pattern of UE 5.8
// FGraphicsPipelineStateInitializer precaching: the compile leaves the render thread, the draw waits for
// the pipeline instead of the frame waiting for the driver).
//
// ONE PROCESS-WIDE COUNT PER ROLE, because the question it answers is process-wide: "is anything the world
// asked for still being compiled?". The two hosts add the ENGINE count to what their ContentGate waits for, so
// the splash / the loading screen does not open on a frame that skips a system pass whose pipeline is still in
// the driver. MATERIAL pipelines are not waited for (AL1-12, UE's PSO precache): a draw whose material pipeline
// is still compiling is drawn with the engine's default surface, so nothing is missing from the revealed frame
// and the window no longer waits seconds for the driver on a cold pipeline cache.
// Pure std (no device), so the rule is testable in `Desert/Tests/Engine/PipelineCacheFile`.
namespace Desert::Graphic
{
    // Who asked for a pipeline, which decides whether the reveal waits for it.
    enum class PipelineRole : uint8_t
    {
        Engine,   ///< a system pass (G-buffer, shadows, the default surface): the reveal waits for it
        Material, ///< a content material's own shader: compiled on demand, drawn with the default until ready
    };
} // namespace Desert::Graphic

namespace Desert::Graphic::PipelineBuilds
{
    // HOW MANY WORKER COMPILES MAY BE IN THE DRIVER AT ONCE (PSO-DRIVER-OOM; UE bounds its PSO precompile the
    // same way, r.ShaderPipelineCache.BatchSize / BackgroundBatchSize). The driver's compiler holds its memory
    // per compile: NVIDIA 610.88 on a cold cache put one DeferredLighting Direct variant at 2-4 s, and with one
    // compile per JobSystem worker (10) the process went from 1770 MB at scene open to the 16384 MB cap and died
    // in nvgpucomp64 (LLVM out of memory): (16384 - 1770) / 10 = 1461 MB per compile. Measured with 4 in flight (12-02, cold cache):
    // the process peaked at 14473 MB beside ~4.3 GB of editor, (14473 - 4300) / 4 = 2543 MB per compile, rounded up below. The
    // budget is what an 8 GB process leaves the compiler beside the ~1.8 GB the editor holds when it opens a
    // scene. The bound is the budget over the per-compile peak, so a driver that grows its compiler changes the
    // measured number, never the bound by hand.
    inline constexpr size_t k_CompilerMemoryBudgetMiB = 6144;
    inline constexpr size_t k_CompilePeakMiB          = 2560;
    inline constexpr size_t k_DriverCompilesInFlight  = k_CompilerMemoryBudgetMiB / k_CompilePeakMiB;
    static_assert( k_DriverCompilesInFlight >= 1, "the compiler budget must hold at least one compile" );

    // One compile running now: what the splash names and how long it has run. A worker compile waiting for a
    // driver slot (Admit) is listed from its request on and its Begin moves to the moment it enters the driver.
    struct InFlightBuild
    {
        std::string                           Name;
        std::chrono::steady_clock::time_point Begin;
        PipelineRole                          Role;
        bool                                  HoldsDriverSlot = false; // admitted through Admit, not yet finished
    };

    // Where a compile waiting for a driver slot stands in its role's queue. A compile whose caller blocks on it
    // (GraphicsPipeline::Create, the synchronous answer) goes first: the thread waiting for it is the window's,
    // and the precompiles behind which it would otherwise queue are the ones nobody is waiting for yet.
    enum class AdmitOrder : uint8_t
    {
        InTurn,     ///< behind the compiles of its role already waiting (CreateAsync)
        CallerWaits ///< ahead of them: its caller is blocked until it lands (Create)
    };

    class Tracker
    {
    public:
        // A compile begins, on the thread that runs or submits it — sync (CompileOn::CallingThread) and async
        // alike, so every graphics-pipeline compile is counted and named. Returns the ticket OnFinished takes.
        // A compile waiting in Admit is pending too: the reveal waits for it as for a running one.
        [[nodiscard]] uint64_t OnStarted( PipelineRole role, std::string_view name );
        // A worker compile of @p ticket asks for one of the k_DriverCompilesInFlight driver slots: @p start (which
        // hands the compile to the JobSystem, and compiles on this thread only when the pool refuses it at
        // shutdown) runs now when a slot is free, else on the thread whose OnFinished frees one: Engine compiles
        // before Material ones, oldest first within a role. It never blocks a worker, so the JobSystem keeps its
        // other workers for the frame and for the pipeline-cache write while the driver is busy.
        // An admitted compile frees its slot in OnFinished, which starts the next waiting one.
        // @p order: CallerWaits puts it at the front of its role's queue (see AdmitOrder).
        void Admit( uint64_t ticket, AdmitOrder order, std::function<void()> start );
        // The compile is done (built or failed): nothing of the pipeline's inputs is read any more.
        void OnFinished( uint64_t ticket );

        // The beat a caller wait (WaitUntil) gives every period: the application installs
        // Core::KeepMainThreadAlive, so a main thread waiting on a compile keeps the window and the boot cover
        // alive. Render core sits below the engine core and cannot call it directly.
        using WaitBeat = void ( * )() noexcept;
        void SetCallerWaitBeat( WaitBeat beat );

        // Compiles of @p role still running.
        size_t Pending( PipelineRole role ) const;
        // Monotonic: compiles ever started. ContentGate's second condition ("the frame just rendered
        // started nothing new") needs a count that moves on START, not only a queue depth.
        uint64_t Started( PipelineRole role ) const;
        // Monotonic: compiles ever finished.
        uint64_t Finished( PipelineRole role ) const;
        // The oldest @p max compiles running now (all roles), oldest first.
        std::vector<InFlightBuild> InFlight( size_t max ) const;

        // Blocks until no compile is running. Shader hot-reload calls it before it replaces a shader's
        // modules, which a running compile is still reading.
        void WaitIdle();
        // Blocks until @p done is true; re-asked after every OnFinished. A synchronous Create (VulkanPipeline)
        // waits here for its worker compile.
        // NOT ON A JOBSYSTEM WORKER: it does not help the pool, so a worker waiting here is the "body waits for
        // an Async" cycle JobSystem.hpp forbids.
        void WaitUntil( const std::function<bool()>& done );

        // What a content pipeline request cost the CALLING thread (the frame): spec checks, layout, state
        // setup and the hand-off. The driver compile is not in it any more; this is the number that says so.
        void RecordCallerBlock( std::chrono::nanoseconds blocked );

        struct CallerCost
        {
            std::chrono::nanoseconds Total{};
            std::chrono::nanoseconds Max{};
        };
        CallerCost CallerBlocked() const;

    private:
        static constexpr size_t Index( PipelineRole role )
        {
            return static_cast<size_t>( role );
        }

        mutable std::mutex                    m_Mutex;
        std::condition_variable               m_Idle;
        std::atomic<WaitBeat>                 m_CallerWaitBeat{ nullptr };
        std::chrono::nanoseconds              m_CallerBlocked{};
        std::chrono::nanoseconds              m_CallerBlockedMax{};
        std::array<size_t, 2>                 m_Pending{};
        std::array<uint64_t, 2>               m_Started{};
        std::array<uint64_t, 2>               m_Finished{};
        std::map<uint64_t, InFlightBuild>     m_InFlight;
        uint64_t                              m_NextTicket = 1;
        // Admitted compiles in the driver now (<= k_DriverCompilesInFlight) and, per role, the ones waiting for
        // a slot (a freed slot serves Engine before Material).
        size_t                                                 m_InDriver = 0;
        std::array<std::deque<std::pair<uint64_t, std::function<void()>>>, 2> m_WaitingForDriver;
    };

    Tracker& Get();

    /// The slowest pipeline compile of this process so far and the totals, from VulkanPipeline's creation feedback
    /// (RUNTIME-BOOT-SHOW D16). Thread-safe: the compiles finish on workers.
    struct CompileStats
    {
        double      SlowestMs = 0.0;
        std::string Slowest;
        uint32_t    Created   = 0;
        uint32_t    CacheHit  = 0;
    };
    /// One finished compile: @p name, its duration and whether the pipeline cache held it.
    void RecordCompile( std::string_view name, double ms, bool cacheHit );
    [[nodiscard]] CompileStats ReadCompileStats();
} // namespace Desert::Graphic::PipelineBuilds
