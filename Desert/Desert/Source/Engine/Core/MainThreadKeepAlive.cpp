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

    KeepAliveScope::KeepAliveScope( std::function<void()> keepAlive, std::function<void()> paintDue )
         : m_KeepAlive( std::move( keepAlive ) ), m_PaintDue( std::move( paintDue ) ), m_Outer( t_Scope )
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
        // The hook decides whether a repaint is due (its own period); most beats paint nothing.
        if ( scope->m_PaintDue )
            scope->m_PaintDue();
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

    std::string_view MainThreadStep() noexcept
    {
        const KeepAliveScope* const scope = t_Scope;
        return scope != nullptr ? std::string_view( scope->m_Step ) : std::string_view{};
    }
} // namespace Desert::Core
