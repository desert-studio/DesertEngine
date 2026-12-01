#pragma once

#include <Editor/Core/TextList.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace Desert::Editor::Control
{
    /**
     * @brief THE ORDER "COMMAND -> FRAME -> SNAPSHOT", MADE A PROPERTY INSTEAD OF A COINCIDENCE.
     *
     * The rule the channel owes its callers is one sentence: a reply leaves only after a frame that
     * already reflects the command it answers. Get it wrong and a snapshot overtakes its own action and
     * shows the state BEFORE it — the same class as "the first render after a shader edit is not
     * evidence", and just as convincing to look at.
     *
     * THE OBVIOUS FORMULATION IS FALSE, so it is worth saying why rather than only saying what. "Execute
     * at the top of OnUpdate, answer after that frame" sounds exact and is not: EditorLayer's update runs
     * a block of DEFERRED work — the dismissed scene views' closes, ServiceDocumentCloses,
     * ServiceSubjectOpenRequests, a pending scene stop — and several commands land in a QUEUE there rather than
     * taking effect where they were issued. Opening a document goes through Core::SubjectOpenRequests; a document
     * refused for want of one of the six renderer slots only raises its dialog on the NEXT ImGui frame. For those,
     * a reply "one frame later" would be a reply about a frame that had not caught up, and it would be right often
     * enough to be trusted and wrong exactly when something interesting happened.
     *
     * SO THE GATE IS NOT COUNTED IN FRAMES, IT IS CONDITIONED ON QUIESCENCE. The reply leaves after a
     * frame that was both PRESENTED and rendered with NOTHING OUTSTANDING. That is a statement about the
     * editor rather than about arithmetic, and it stays true when somebody adds a fourth deferred queue —
     * provided they add it to the census below, which the compiler makes them do.
     *
     * Pure: no ImGui, no renderer, no globals, no clock. The editor samples the flags and drives this;
     * a suite drives it with flags of its own.
     */

    /// EVERY KIND OF WORK THAT CAN STILL BE OUTSTANDING WHEN A FRAME IS DRAWN.
    ///
    /// An enumeration and not a handful of bools, so the census below can be closed at COMPILE TIME. A
    /// bool added to a struct is a bool some `&&` chain forgets; an enumerator added here without a name
    /// beside it does not build. That matters more than it looks: a missing entry does not fail loudly,
    /// it makes the gate open one frame early, which is the exact defect this file exists to prevent and
    /// the hardest kind to see.
    enum class PendingWork : std::size_t
    {
        StartupLoading,     ///< the staged boot is still running; the scene is not even rendered yet
        SceneLoad,          ///< a scene load is queued for between frames
        NewScene,           ///< Ctrl+N / File -> New, queued the same way
        SceneView,          ///< a new scene view (viewport + renderer + slot) is being added
        SceneStop,          ///< leaving Play, which tears down and recreates GPU render resources
        DocumentCloses,     ///< documents dismissed but not yet destroyed behind the device-idle wait
        AssetOpens,         ///< asset documents requested but not yet built
        OpenRefusal,        ///< an open was refused and its dialog has not been raised yet
        ControlNudge,       ///< a control-rig nudge is queued, or has been applied but not yet drawn
        PointerDrag,        ///< a `drag` is still feeding ImGui, or its release has not been drawn yet
        GameTime,           ///< an `advance` is waiting for Play's simulated clock to reach its mark
        FrameCount,         ///< a `frames` is waiting for its number of presented frames
        ReflectionCaptures, ///< the active scene's reflection captures are still being written for the first time
        TexturesStreaming,  ///< texture loads are in flight (the frame shows placeholders where they land)
        ModelingAccept,     ///< a modeling tool's Accept is raised and waits for its background compute to land
        ModelingPreview,    ///< a modeling tool's preview is not yet on screen (just opened, setting changed,
                            ///< computing)
        Displacement, ///< the frame drew a displaced primitive's base mesh while its twin was still tessellating
        SubsurfaceHistory, ///< a view's subsurface scatter has not yet averaged its full history window
        MiniMapBuild, ///< a Build Minimap is still capturing the world tile by tile; its texture is not written
                      ///< yet
        MeshDrops,    ///< a dropped mesh is still being imported on a worker, or is cooked but not yet spawned
        MaterialPipelines, ///< the frame drew a material's default surface while its own pipeline compiled
        GrassInstances, ///< the frame drew grass whose instance buffers were sized for another view (a camera cut)
        MaterialBake,   ///< a Bake Material to Textures is still rendering its slot; its textures are not written
                        ///< yet
        EditorHLODs, ///< a saved HLOD the editor wants drawn is still being read or made (its cell is drawn empty)
        WindowCapture,  ///< a `shot.window` waits and the frame holds no copy of the window to answer it with
        ViewportRedraw, ///< a `shot.*` waits and the frame's viewport is not drawn after the request
        Count
    };

    /// What each kind is CALLED when a refusal has to name it. Same order as the enumerators; the
    /// static_assert below is what keeps it that way.
    inline constexpr const char* kPendingWorkNames[] = {
         "the staged startup is still loading",
         "a scene load is queued",
         "a new scene is queued",
         "a new scene view is being added",
         "leaving Play is queued",
         "documents are waiting to be destroyed",
         "asset documents are waiting to be opened",
         "a refused open has not shown its dialog yet",
         "a control-rig nudge has not reached a drawn frame yet",
         "a pointer drag is still playing",
         "Play's simulated time has not yet advanced as far as asked",
         "fewer frames have been presented than a 'frames' asked for",
         "the reflection captures are still being filled for the first time",
         "textures are still streaming in",
         "a modeling tool's Accept is waiting for its background compute",
         "a modeling tool's preview is still being computed (the frame shows the input or the last preview)",
         "displaced geometry is still being tessellated (the frame drew the base mesh)",
         "the subsurface scatter's history is still converging (a Scale change, a camera cut or the first frames)",
         "Build Minimap is still capturing the world tile by tile (its texture is not written yet)",
         "a dropped mesh is still being imported (the viewport shows 'Loading meshes' and an empty entity)",
         "a material's pipeline is still compiling (the frame drew the default surface in its place)",
         "the grass is still being counted after a camera cut (the field drew truncated)",
         "Bake Material to Textures is still rendering its slot (its texture assets are not written yet)",
         "a saved HLOD the editor shows is still being read (the viewport draws its cell without it)",
         "the frame holds no copy of the window to answer 'shot.window' with (the copy is recorded on a frame "
         "expected to settle, one at a time)",
         "the viewport has not drawn a frame since the shot was requested (a shot is never the picture an earlier "
         "request already saw)",
    };

    static_assert( std::size( kPendingWorkNames ) == static_cast<std::size_t>( PendingWork::Count ),
                   "Every PendingWork enumerator needs a name beside it. This is the census that keeps the "
                   "reply gate honest: a kind of outstanding work nobody named is a kind nothing waits for, "
                   "and the gate would open on a frame that had not caught up." );

    /// WORK A COMMAND STARTS AND DOES NOT WAIT FOR. A background run answers its command at once ("started")
    /// and is reported beside the census above, never in it: a New Landscape run or a Build HLODs is a separate
    /// user-facing job with its own progress, not the effect of the command, so the reply does not stand behind
    /// it (UE runs Build HLODs as the builder commandlet's job behind a progress notification; a Remote Control
    /// client polls). A client that needs the result polls `state` until Idle() - DesertCtl `wait-idle` - and
    /// reads its progress and its outcome there. Closed at compile time the same way as PendingWork.
    enum class BackgroundWork : std::size_t
    {
        LandscapeGenerate, ///< a New Landscape run is on the JobSystem and not yet applied to the scene
        HLODBuild,  ///< a Build HLODs is running (its worker phases or its bakes); its HLOD files are not all
                    ///< written
        LiveCoding, ///< Live Coding scans, compiles or links a patch, or holds one for the next frame boundary
        Count
    };

    inline constexpr const char* kBackgroundWorkNames[] = {
         "a new landscape is being generated",
         "Build HLODs is running",
         "Live Coding is compiling or applying a patch",
    };

    /// One background run as its owner reports it each frame: whether it runs, where it is (the words after its
    /// name in `state`), and how the last run of that kind ENDED - kept by the owner until the next one starts, so
    /// a client that polled until idle reads the outcome in the same `state` that said idle.
    struct BackgroundReport
    {
        bool        Running = false;
        std::string Progress; // "" when it runs without a stage to name, or does not run
        std::string Outcome;  // "" when none has finished since the editor started
    };

    static_assert( std::size( kBackgroundWorkNames ) == static_cast<std::size_t>( BackgroundWork::Count ),
                   "Every BackgroundWork enumerator needs a name beside it." );

    /// The editor's outstanding work, as one value. Held rather than queried so the SAMPLE that a frame
    /// was rendered under is the sample the gate later judges it by — asking again after the fact would
    /// answer about a different moment.
    class EditorQuiescence
    {
    public:
        void Set( PendingWork kind, bool pending ) noexcept
        {
            m_Pending[static_cast<std::size_t>( kind )] = pending;
        }

        [[nodiscard]] bool Get( PendingWork kind ) const noexcept
        {
            return m_Pending[static_cast<std::size_t>( kind )];
        }

        /// Nothing outstanding at all. A loop over the census rather than a chain of `&&`, which is the
        /// other half of why PendingWork is an enumeration: a chain can omit a term and still compile.
        [[nodiscard]] bool Settled() const noexcept
        {
            for ( bool pending : m_Pending )
                if ( pending )
                    return false;
            return true;
        }

        /// What is outstanding, in words, for a refusal. Empty when Settled().
        [[nodiscard]] std::string Describe() const
        {
            std::vector<const char*> outstanding;
            for ( std::size_t i = 0; i < m_Pending.size(); ++i )
                if ( m_Pending[i] )
                    outstanding.push_back( kPendingWorkNames[i] );
            return TextTemplates::JoinList( outstanding, "; " );
        }

        void Set( BackgroundWork kind, bool running ) noexcept
        {
            m_Background[static_cast<std::size_t>( kind )] = running;
        }

        void Set( BackgroundWork kind, const BackgroundReport& report )
        {
            const auto i    = static_cast<std::size_t>( kind );
            m_Background[i] = report.Running;
            m_Progress[i]   = report.Running ? report.Progress : std::string();
            m_Outcome[i]    = report.Outcome;
        }

        [[nodiscard]] bool Get( BackgroundWork kind ) const noexcept
        {
            return m_Background[static_cast<std::size_t>( kind )];
        }

        /// Settled AND no background run: what a client polls for before it photographs a result.
        [[nodiscard]] bool Idle() const noexcept
        {
            for ( bool running : m_Background )
                if ( running )
                    return false;
            return Settled();
        }

        /// The background runs, in words, each with its progress. Empty when none runs. Never part of Describe():
        /// no reply waits on them.
        [[nodiscard]] std::string DescribeBackground() const
        {
            std::vector<std::string> outstanding;
            for ( std::size_t i = 0; i < m_Background.size(); ++i )
                if ( m_Background[i] )
                    outstanding.push_back( m_Progress[i].empty() ? std::string( kBackgroundWorkNames[i] )
                                                                 : std::format( "{} ({})", kBackgroundWorkNames[i],
                                                                                m_Progress[i] ) );
            return TextTemplates::JoinList( outstanding, "; " );
        }

        /// How the last background run of each kind ended, in words ("" when none has). Read beside idle.
        [[nodiscard]] std::string DescribeOutcomes() const
        {
            std::vector<std::string> outcomes;
            for ( const std::string& outcome : m_Outcome )
                if ( !outcome.empty() )
                    outcomes.push_back( outcome );
            return TextTemplates::JoinList( outcomes, "; " );
        }

    private:
        static constexpr std::size_t kBackgroundCount = static_cast<std::size_t>( BackgroundWork::Count );

        std::array<bool, static_cast<std::size_t>( PendingWork::Count )> m_Pending{};
        std::array<bool, kBackgroundCount>                               m_Background{};
        std::array<std::string, kBackgroundCount>                        m_Progress{};
        std::array<std::string, kBackgroundCount>                        m_Outcome{};
    };

    /// What a presented frame did to the gate.
    enum class GateVerdict
    {
        Idle,       ///< nothing is waiting on this gate
        Waiting,    ///< this frame did not discharge it (too early, or work still outstanding)
        Discharged, ///< THIS frame reflects the command; the reply may leave, the shot may be taken
        TimedOut,   ///< the editor never settled; the caller must REFUSE, not keep waiting
    };

    /**
     * @brief WHICH OF THE TWO WAITS THE GATE IS SERVING. One gate, two things it can be holding.
     *
     * The gate began as one wait — "the command has run; hold its reply until a frame proves it landed" —
     * and that wait can only ever be armed by an editor that was already up. The channel needed a second
     * one for the opposite moment: a request that arrived BEFORE the editor had read the project, which
     * used to be answered anyway, from a state that was half built. Measured: `commands` reports 106 of
     * this project's 130 openable assets for 3.3 s of every boot, successfully.
     *
     * SAME MECHANISM, NOT A SECOND ONE, and that is the whole reason this is an enumerator here rather
     * than a readiness flag somewhere else. Both waits ask one question — "has a PRESENTED frame been
     * rendered with nothing outstanding?" — of one census (PendingWork, whose `StartupLoading` entry was
     * already there and already correct). A separate readiness signal would be a second answer to that
     * question, and the two would disagree on the frame that mattered.
     *
     * The difference is only in what a discharge MEANS, and it is entirely the caller's:
     *   Readiness -> the request has not run yet; run it now, then arm again for its effect.
     *   Effect    -> the request has run; release its reply, or take its capture.
     */
    enum class GateSubject
    {
        Nothing,   ///< the gate is not armed
        Readiness, ///< a request is parked, unexecuted, until the editor has finished coming up
        Effect,    ///< a request has executed; its reply waits for the frame that shows it
    };

    /**
     * @brief The gate itself: armed when a command is executed, discharged by the first frame that
     *        proves the command landed.
     *
     * One command in flight at a time. That is a decision and not a limitation of the implementation:
     * every command runs on the editor thread between frames, so two of them are sequential anyway, and
     * a queue would only let a client believe otherwise. It also makes the guarantee a client can state
     * in one line — "when the reply arrives, the frame that shows it has already been presented" —
     * instead of one per outstanding request.
     */
    class FrameGate
    {
    public:
        /// The clock every wait is measured on. Monotonic, so a wall-clock change cannot time a wait out.
        using Clock = std::chrono::steady_clock;

        /// How long the gate will wait, IN WALL-CLOCK TIME, for a raised PendingWork bit to drop before it
        /// refuses. ONE RULE FOR EVERY KIND: the gate holds the reply exactly as long as the census says work
        /// the command started is outstanding — a staged boot, a scene load, a document close behind the
        /// device-idle wait, a modeling Accept waiting on its background compute (Voxel Count 128 is 8.8 s,
        /// measured) — and the budget only exists so that a WEDGED editor, one whose bit never drops, still
        /// answers with a refusal that names the bit. This is UE's Accept: the tool waits on
        /// HaveValidResult however long the compute takes, it does not give up after N ticks.
        ///
        /// WHY NOT FRAMES (the rule this replaces, 240 frames). A frame budget is a statement about how much
        /// work happens per frame, and that is only true of work that is paced BY frames — the staged boot,
        /// one stage per frame. Work that runs on the JobSystem beside the frames finishes in seconds,
        /// whatever the frame rate; the faster the editor draws, the sooner a frame budget expired on a
        /// compute that was going exactly as asked, so a long Voxel Accept was refused on a fast machine.
        /// Seconds are the unit both kinds share. Ten minutes covers a boot measured at five minutes on a
        /// loaded machine with room to spare; a client that wants a shorter leash keeps its own.
        static constexpr Clock::duration kSettleBudget = std::chrono::minutes( 10 );

        /// A command has just run, during the update of frame @p executedOnFrame. The gate now waits for
        /// that frame or a later one to be presented in a settled state.
        void ArmAfterExecution( uint64_t executedOnFrame, Clock::time_point now ) noexcept
        {
            m_Subject         = GateSubject::Effect;
            m_ExecutedOnFrame = executedOnFrame;
            m_FramesWaited    = 0;
            m_ArmedAt         = now;
            m_Waited          = Clock::duration::zero();
        }

        /// A request arrived on frame @p arrivedOnFrame and has NOT been run: the editor has not finished
        /// coming up. The gate holds it until a presented frame proves it has.
        ///
        /// The frame ordering condition is kept identical to the executed case rather than dropped as
        /// vacuous, because the two failures it prevents are the same failure: a frame that was already in
        /// flight when the request arrived says nothing about the request.
        void ArmForReadiness( uint64_t arrivedOnFrame, Clock::time_point now ) noexcept
        {
            m_Subject         = GateSubject::Readiness;
            m_ExecutedOnFrame = arrivedOnFrame;
            m_FramesWaited    = 0;
            m_ArmedAt         = now;
            m_Waited          = Clock::duration::zero();
        }

        [[nodiscard]] GateSubject Holding() const noexcept
        {
            return m_Subject;
        }

        [[nodiscard]] bool IsArmed() const noexcept
        {
            return m_Subject != GateSubject::Nothing;
        }

        [[nodiscard]] uint32_t FramesWaited() const noexcept
        {
            return m_FramesWaited;
        }

        /// Wall-clock time from arming to the last frame judged — what the budget is spent against.
        [[nodiscard]] Clock::duration Waited() const noexcept
        {
            return m_Waited;
        }

        /**
         * @brief A frame has been PRESENTED. Judge it.
         *
         * @param frame       That frame's index, from the same counter ArmAfterExecution was given.
         * @param quiescence  The outstanding work sampled while that frame was being BUILT — after the
         *                    deferred queues drained and before the scene was rendered. Sampled then and
         *                    not now, because "was anything outstanding when this picture was made" is
         *                    the question; by the time the frame is out, the answer has moved on.
         * @param now         When the frame was presented, on the clock the gate was armed with.
         *
         * Discharges AT MOST ONCE per arming: the verdict is Discharged on exactly the frame that proves
         * the command, and Idle from then until the gate is armed again. A gate that could discharge
         * twice would send two replies to one request.
         */
        [[nodiscard]] GateVerdict ObserveFramePresented( uint64_t frame, const EditorQuiescence& quiescence,
                                                         Clock::time_point now ) noexcept
        {
            if ( m_Subject == GateSubject::Nothing )
                return GateVerdict::Idle;

            // A frame that STARTED before the command ran cannot show it, whatever its quiescence says.
            // This is the ordering half of the guarantee, and it is separate from the settling half on
            // purpose: the two failures it prevents are different ones, and a single condition covering
            // both would be right for the wrong reason.
            if ( frame < m_ExecutedOnFrame )
                return GateVerdict::Waiting;

            ++m_FramesWaited;
            m_Waited = now - m_ArmedAt;

            if ( quiescence.Settled() )
            {
                m_Subject = GateSubject::Nothing;
                return GateVerdict::Discharged;
            }

            if ( m_Waited >= kSettleBudget )
            {
                m_Subject = GateSubject::Nothing;
                return GateVerdict::TimedOut;
            }

            return GateVerdict::Waiting;
        }

        /**
         * @brief Would THIS frame discharge the gate, asked without discharging it?
         *
         * Exists because a capture of the composited frame has to be RECORDED while that frame is still
         * being built — a swapchain image may only be touched between its acquire and its present, so a
         * copy issued after the present is a spec violation (measured: "vkQueueSubmit(): performs a layout
         * transition on presentable VkImage, but the image has not been acquired"). The editor therefore
         * has to know, before it submits, whether this is the frame the reply is waiting for.
         *
         * Same rule as ObserveFramePresented, but NOT the same inputs: the census entries only the frame
         * itself decides are known at its announcement, after the copy had to be recorded. The caller asks
         * with those left out (ControlService::RecordWindowCaptureIfDue), so every frame that can discharge
         * records its copy; the judgement holds a frame without one as unsettled
         * (PendingWork::WindowCapture), and a copy whose frame did not discharge is released.
         */
        [[nodiscard]] bool WouldDischarge( uint64_t frame, const EditorQuiescence& quiescence ) const noexcept
        {
            return m_Subject != GateSubject::Nothing && frame >= m_ExecutedOnFrame && quiescence.Settled();
        }

        /// Abandon the wait — the connection went away, or the editor is shutting down. Distinct from a
        /// discharge so a caller cannot mistake "nobody is listening" for "the frame proved it".
        void Disarm() noexcept
        {
            m_Subject      = GateSubject::Nothing;
            m_FramesWaited = 0;
            m_Waited       = Clock::duration::zero();
        }

    private:
        GateSubject m_Subject         = GateSubject::Nothing;
        uint64_t    m_ExecutedOnFrame = 0;
        uint32_t    m_FramesWaited    = 0;
        Clock::time_point m_ArmedAt{};
        Clock::duration   m_Waited = Clock::duration::zero();
    };

    /// How long a refused wait lasted, in the unit the budget is in (seconds) and the frames it spanned.
    [[nodiscard]] inline std::string DescribeWait( uint32_t framesWaited, FrameGate::Clock::duration waited )
    {
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>( waited ).count();
        return std::to_string( seconds ) + " s (" + std::to_string( framesWaited ) + " frames)";
    }

    /**
     * @brief The refusal a readiness wait owes its caller when the editor never came up.
     *
     * A SEPARATE MESSAGE FROM THE ONE BELOW, and not for tidiness: the two failures are at opposite ends
     * of the request. This one means the command NEVER RAN, so nothing in the editor changed; the settle
     * timeout below means it ran and the reply cannot vouch for the picture. A client told the wrong one
     * either retries something that already happened or gives up on something that never did.
     *
     * It names the outstanding work for the same reason, and in the same words `state`'s `quiescence`
     * section uses — so a client that polled `state` while waiting recognises the phrase in the refusal.
     */
    [[nodiscard]] inline std::string DescribeReadinessTimeout( const EditorQuiescence&    quiescence,
                                                               uint32_t                   framesWaited,
                                                               FrameGate::Clock::duration waited )
    {
        const std::string outstanding = quiescence.Describe();
        return std::format(
             "the editor had not finished coming up after {}, so this request was NOT run — "
             "answering it from a half-built editor would have produced a successful reply about a "
             "project it has not read yet. Still outstanding: {}. Ask 'state' for the same census at any "
             "moment; it answers throughout the boot.",
             DescribeWait( framesWaited, waited ),
             outstanding.empty() ? std::string( "nothing — which means the gate and the census "
                                                "disagree, and that is a defect in the channel itself" )
                                 : outstanding );
    }

    /// The refusal a TimedOut verdict owes its caller. Names what never finished, because "the editor did
    /// not settle" alone tells the reader nothing they can act on.
    [[nodiscard]] inline std::string DescribeSettleTimeout( const EditorQuiescence&    quiescence,
                                                            uint32_t                   framesWaited,
                                                            FrameGate::Clock::duration waited )
    {
        const std::string outstanding = quiescence.Describe();
        return std::format(
             "the editor did not reach a settled frame within {}, so this reply cannot promise "
             "that a rendered frame reflects the command. Still outstanding: {}.",
             DescribeWait( framesWaited, waited ),
             outstanding.empty() ? std::string( "nothing — which means the gate and the census "
                                                "disagree, and that is a defect in the channel itself" )
                                 : outstanding );
    }
} // namespace Desert::Editor::Control
