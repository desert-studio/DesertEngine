#include <Engine/Core/MainThreadKeepAlive.hpp>

#include <utility>

namespace Desert::Core
{
    namespace
    {
        // The scope installed on this thread: the window's thread has one for the Application's whole life, every
        // other thread has none (no other thread owns a window; see the header).
        thread_local KeepAliveScope* t_Scope = nullptr;
    } // namespace

    KeepAliveScope::KeepAliveScope( std::function<void()> keepAlive )
         : m_KeepAlive( std::move( keepAlive ) ), m_Outer( t_Scope ), m_Last( std::chrono::steady_clock::now() )
    {
        t_Scope = this;
    }

    KeepAliveScope::~KeepAliveScope()
    {
        // Scopes nest on one thread and die in reverse order of installation (they are RAII on that thread).
        t_Scope = m_Outer;
    }

    void NoteMainThreadBeat() noexcept
    {
        KeepAliveScope* const scope = t_Scope;
        if ( scope == nullptr )
            return;

        // THE GAP ENDS HERE: the time since the previous beat is charged to the step that held the thread.
        const auto   now   = std::chrono::steady_clock::now();
        const double gapMs = std::chrono::duration<double, std::milli>( now - scope->m_Last ).count();
        if ( gapMs > scope->m_Gaps.LongestMs )
        {
            scope->m_Gaps.LongestMs = gapMs;
            scope->m_Gaps.LongestAt = scope->m_Step;
        }
        ++scope->m_Gaps.Beats;
        scope->m_Last = now;
    }

    void KeepMainThreadAlive() noexcept
    {
        KeepAliveScope* const scope = t_Scope;
        if ( scope == nullptr )
            return;
        // The window's hook only tells the OS the thread lives; it delivers nothing (Window::KeepAlive).
        if ( scope->m_KeepAlive )
            scope->m_KeepAlive();
        NoteMainThreadBeat();
    }

    void SetMainThreadStep( const std::string_view step ) noexcept
    {
        if ( KeepAliveScope* const scope = t_Scope )
            scope->m_Step.assign( step );
    }

    MainThreadGaps TakeMainThreadGaps() noexcept
    {
        KeepAliveScope* const scope = t_Scope;
        if ( scope == nullptr )
            return {};
        // TAKEN: the reader gets the gaps of its window (the boot) and the next reader starts from zero. The open
        // gap keeps running from the last beat; taking is not a beat.
        return std::exchange( scope->m_Gaps, MainThreadGaps{} );
    }
} // namespace Desert::Core
