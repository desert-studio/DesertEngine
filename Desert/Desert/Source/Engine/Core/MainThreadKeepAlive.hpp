#pragma once

// RUNTIME-BOOT-SHOW, reworked by LOADING-SCREEN (package A).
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
// THE COVER MOVES WHILE THE THREAD IS BUSY. The scope's second hook repaints what the window shows before the
// swapchain presents (the boot cover's motion, Core/BootCover.hpp) when its period is due; a keep-alive and a beat
// both reach it, so the bar moves inside every wait and between every slice. What the boot report measures is the
// cover's PAINT gap (BootCover::LongestPaintGapMs), not these calls: a call that repaints nothing is not a frame.
//
// An ambient scope, the ResourceAttributionScope pattern (Engine/Graphic/ResourceLedger.hpp): the Application
// installs one for its whole life on the thread that owns the window; a wait on any other thread finds none and
// that is correct, not a fallback - no other thread owns a window.

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace Desert::Core
{
    /// The longest a main-thread wait may go without calling KeepMainThreadAlive (the acceptance gap is 100 ms).
    inline constexpr std::chrono::milliseconds kKeepAlivePeriod{ 25 };

    class KeepAliveScope
    {
    public:
        /// @p keepAlive tells the OS the thread lives and delivers nothing (Window::KeepAlive). @p paintDue
        /// repaints what the window shows while the thread is busy, when that is due (BootCoverHost::PaintDue);
        /// empty for an application with nothing to paint before its first present. Installs both for this thread;
        /// a second scope on the same thread nests and restores the outer one on destruction.
        KeepAliveScope( std::function<void()> keepAlive, std::function<void()> paintDue );
        ~KeepAliveScope();

        KeepAliveScope( const KeepAliveScope& )            = delete;
        KeepAliveScope& operator=( const KeepAliveScope& ) = delete;

    private:
        std::function<void()> m_KeepAlive;
        std::function<void()> m_PaintDue;
        KeepAliveScope*       m_Outer = nullptr;
        std::string           m_Step;

        friend void             KeepMainThreadAlive() noexcept;
        friend void             NoteMainThreadBeat() noexcept;
        friend void             SetMainThreadStep( std::string_view step ) noexcept;
        friend std::string_view MainThreadStep() noexcept;
    };

    /// Tells the OS this thread lives (the installed scope's hook) and repaints the cover if due. No scope on this
    /// thread: does nothing, which is every worker thread.
    void KeepMainThreadAlive() noexcept;

    /// The thread is between two pieces of its work (a boot slice ended, a worker step polled): repaints the cover
    /// if due, with no OS call.
    void NoteMainThreadBeat() noexcept;

    /// The step the main thread is working on (BootSequence sets it before running a step); the cover's paint gap
    /// is charged to it.
    void SetMainThreadStep( std::string_view step ) noexcept;

    /// The step last set on this thread's scope; empty on a thread with no scope or before the first step.
    [[nodiscard]] std::string_view MainThreadStep() noexcept;
} // namespace Desert::Core
