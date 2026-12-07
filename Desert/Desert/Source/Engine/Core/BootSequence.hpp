#pragma once

// RUNTIME-BOOT-SHOW contract. Committed before any package starts; edited by none.
//
// A BOOT IS A LIST OF STEPS THE LOOP ADVANCES, never one call. The Runtime's OnAttach used to run the whole boot
// (RuntimeLayer.cpp:232-429) before Application::Run reached its first ProcessEvents (Application.cpp:410). Now
// OnAttach only builds the list; RuntimeLayer::OnUpdate calls Advance(budget) once per loop iteration, between the
// loop's ProcessEvents and the loading screen's present. The editor's staged boot (EditorStartup, one stage per
// frame) is the same idea; this one is time-budgeted so a cheap step does not cost a frame.
//
// TWO KINDS OF STEP:
//  - Sliced: called again and again on the main thread; each call does at most `budget` of work and returns
//    More or Done (CompileShaders' register loop, the renderer's AdvanceRendererBuild, a closure poll).
//  - Worker: the body runs once on a JobSystem worker; the main thread polls its completion each Advance. Only
//    for bodies that touch no thread-affine state (file reads, parses into structures nobody reads until Done).
// A step's error ends the sequence; Advance returns it and the host decides (the Runtime returns it from OnUpdate's
// boot path, exactly as OnAttach returned it before). Errors are values; nothing throws.

#include <Common/Core/ResultStr.hpp>
#include <Engine/Core/StartupProgress.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Desert::Core
{
    enum class StepState
    {
        More, ///< call again next Advance
        Done
    };

    using SlicedBody = std::function<Common::ResultStr<StepState>( std::chrono::steady_clock::time_point deadline )>;
    using WorkerBody = std::function<Common::BoolResultStr()>;

    struct BootStep
    {
        std::string Label;    ///< shown on the loading screen and logged ("[Runtime/Startup] stage N 'Label' took")
        std::string PhaseKey; ///< the StartupProgress phase this step reports under (its plan row)
        SlicedBody  Sliced;   ///< exactly one of Sliced / Worker is set
        WorkerBody  Worker;
    };

    struct BootStepTiming
    {
        std::string Label;
        double      WallMs = 0.0; ///< first call to Done, loop time included
        double      MainMs = 0.0; ///< main-thread time spent inside the step
        double      LongestSliceMs = 0.0;
    };

    class BootSequence
    {
    public:
        /// @p progress is the host's (non-owning; may be null when nobody watches). The sequence calls BeginPhase
        /// when a step starts and Finish after the last one.
        BootSequence( std::string host, StartupProgress* progress );
        ~BootSequence();

        BootSequence( const BootSequence& )            = delete;
        BootSequence& operator=( const BootSequence& ) = delete;

        void Add( BootStep step );

        /// Runs steps until @p budget is spent or a step returns More / a worker is still busy. Sets the
        /// MainThreadKeepAlive step label before each step. Returns true once every step is Done; an error ends it.
        [[nodiscard]] Common::ResultStr<bool> Advance( std::chrono::milliseconds budget );

        [[nodiscard]] bool                               Finished() const;
        [[nodiscard]] std::string_view                   CurrentLabel() const;
        [[nodiscard]] std::size_t                        CurrentIndex() const;
        [[nodiscard]] std::size_t                        Count() const;
        [[nodiscard]] const std::vector<BootStepTiming>& Timings() const;

        /// One line per step, the same "[<host>/Startup] stage N 'Label' took X ms" form BootTimeline logs.
        void LogSummary() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_Impl;
    };
} // namespace Desert::Core
