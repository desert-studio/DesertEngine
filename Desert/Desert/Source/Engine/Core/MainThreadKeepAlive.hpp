#pragma once

// RUNTIME-BOOT-SHOW contract. Committed before any package starts; edited by none.
//
// THE MAIN THREAD NEVER GOES QUIET. Windows marks a window "Not Responding" (and paints the ghost) when its thread
// has not retrieved a message for 5 s (IsHungAppWindow); 12-07 the Runtime spent minutes inside OnAttach with no
// call into the message queue at all. Every wait the main thread does on work it cannot split (a driver compile, a
// loader's closure, the device bring-up) calls KeepMainThreadAlive() at least every kKeepAlivePeriod.
//
// KEEPING ALIVE DELIVERS NOTHING. The hook a window installs only tells the OS the thread is alive (Windows:
// PeekMessageW(PM_NOREMOVE); macOS: nextEventMatchingMask dequeue:NO). No callback fires, no engine event is
// routed, so a wait deep inside a render system's constructor cannot be re-entered by a resize or a close. The
// events wait in the queue for the loop's own Window::ProcessEvents.
//
// An ambient scope, the ResourceAttributionScope pattern (Engine/Graphic/ResourceLedger.hpp): the Application
// installs one for its whole life on the thread that owns the window; a wait on any other thread finds none and
// that is correct, not a fallback - no other thread owns a window.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace Desert::Core
{
    /// The longest a main-thread wait may go without calling KeepMainThreadAlive (the acceptance gap is 100 ms).
    inline constexpr std::chrono::milliseconds kKeepAlivePeriod{ 25 };

    /// The longest main-thread gap between two keep-alives or presents during the boot, and where it was.
    /// Written only by the thread that installed the scope; read by the Runtime's boot report on the same thread.
    struct MainThreadGaps
    {
        double      LongestMs = 0.0;
        std::string LongestAt; ///< the boot step (BootSequence step label) that held the thread, "" before the first
        uint64_t    Beats     = 0;
    };

    class KeepAliveScope
    {
    public:
        /// @p keepAlive tells the OS the thread lives and delivers nothing (Window::KeepAlive). Installs it for this
        /// thread; a second scope on the same thread nests and restores the outer one on destruction.
        explicit KeepAliveScope( std::function<void()> keepAlive );
        ~KeepAliveScope();

        KeepAliveScope( const KeepAliveScope& )            = delete;
        KeepAliveScope& operator=( const KeepAliveScope& ) = delete;

    private:
        std::function<void()> m_KeepAlive;
        KeepAliveScope*       m_Outer = nullptr;
        MainThreadGaps        m_Gaps;
        std::chrono::steady_clock::time_point m_Last;
        std::string           m_Step;

        friend void KeepMainThreadAlive() noexcept;
        friend void NoteMainThreadBeat() noexcept;
        friend void SetMainThreadStep( std::string_view step ) noexcept;
        friend MainThreadGaps TakeMainThreadGaps() noexcept;
    };

    /// Tells the OS this thread lives (the installed scope's hook) and counts a beat. No scope on this thread: does
    /// nothing, which is every worker thread.
    void KeepMainThreadAlive() noexcept;

    /// A beat with no OS call: a present or the loop's own Window::ProcessEvents. Closes the current gap.
    void NoteMainThreadBeat() noexcept;

    /// The step the next gap is charged to (BootSequence sets it before running a step).
    void SetMainThreadStep( std::string_view step ) noexcept;

    /// The gaps measured so far on this thread's scope; a thread with no scope reads zeros.
    [[nodiscard]] MainThreadGaps TakeMainThreadGaps() noexcept;
} // namespace Desert::Core
