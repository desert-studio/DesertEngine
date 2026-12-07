#include <Engine/Graphic/PipelineBuilds.hpp>

#include <Engine/Core/MainThreadKeepAlive.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <utility>

namespace Desert::Graphic::PipelineBuilds
{
    uint64_t Tracker::OnStarted( const PipelineRole role, const std::string_view name )
    {
        const std::lock_guard lock( m_Mutex );
        ++m_Pending[Index( role )];
        ++m_Started[Index( role )];
        const uint64_t ticket = m_NextTicket++;
        m_InFlight.emplace( ticket, InFlightBuild{ .Name  = std::string( name ),
                                                   .Begin = std::chrono::steady_clock::now(),
                                                   .Role  = role } );
        return ticket;
    }

    void Tracker::Admit( const uint64_t ticket, const AdmitOrder order, std::function<void()> start )
    {
        {
            const std::lock_guard lock( m_Mutex );
            const auto            found = m_InFlight.find( ticket );
            // Only OnFinished of a known ticket gives a slot back, so an unknown one never takes one.
            assert( found != m_InFlight.end() && "PipelineBuilds: a ticket admitted before OnStarted" );
            if ( found != m_InFlight.end() )
            {
                if ( m_InDriver == k_DriverCompilesInFlight )
                {
                    auto& queue = m_WaitingForDriver[Index( found->second.Role )];
                    if ( order == AdmitOrder::CallerWaits )
                        queue.emplace_front( ticket, std::move( start ) );
                    else
                        queue.emplace_back( ticket, std::move( start ) );
                    return;
                }
                ++m_InDriver;
                found->second.HoldsDriverSlot = true;
            }
        }
        // Outside the lock: the hand-off may run the compile on this thread when the pool refuses it.
        start();
    }

    void Tracker::OnFinished( const uint64_t ticket )
    {
        std::function<void()> next;
        {
            const std::lock_guard lock( m_Mutex );
            const auto            found = m_InFlight.find( ticket );
            // A ticket is OnStarted's answer and is finished once; anything else is a defect of the caller.
            assert( found != m_InFlight.end() && "PipelineBuilds: a ticket finished twice or never started" );
            if ( found == m_InFlight.end() )
                return;
            const size_t role = Index( found->second.Role );
            --m_Pending[role];
            ++m_Finished[role];
            if ( found->second.HoldsDriverSlot )
            {
                // The freed slot goes straight to a waiting compile, so m_InDriver stays as it is: the front
                // Engine one first (the reveal waits for those, a synchronous Create's caller is at the front),
                // then the front Material one, which a draw only waits for with the default surface.
                auto& engine  = m_WaitingForDriver[Index( PipelineRole::Engine )];
                auto& queue   = engine.empty() ? m_WaitingForDriver[Index( PipelineRole::Material )] : engine;
                if ( queue.empty() )
                    --m_InDriver;
                else
                {
                    auto [waiting, start] = std::move( queue.front() );
                    queue.pop_front();
                    const auto admitted = m_InFlight.find( waiting );
                    if ( admitted != m_InFlight.end() )
                    {
                        admitted->second.HoldsDriverSlot = true;
                        admitted->second.Begin           = std::chrono::steady_clock::now();
                    }
                    next = std::move( start );
                }
            }
            m_InFlight.erase( found );
        }
        m_Idle.notify_all();
        if ( !next )
            return;
        // A TRAMPOLINE, NOT A RECURSION: a hand-off the shutting-down pool refuses compiles on this thread and
        // ends in OnFinished again, which would start the next waiting compile one stack frame deeper each time.
        // The nested OnFinished queues its start here and the outermost one runs them in a loop.
        thread_local bool                              t_Starting = false;
        thread_local std::deque<std::function<void()>> t_Deferred;
        if ( t_Starting )
        {
            t_Deferred.push_back( std::move( next ) );
            return;
        }
        t_Starting = true;
        next();
        while ( !t_Deferred.empty() )
        {
            std::function<void()> deferred = std::move( t_Deferred.front() );
            t_Deferred.pop_front();
            deferred();
        }
        t_Starting = false;
    }

    size_t Tracker::Pending( const PipelineRole role ) const
    {
        const std::lock_guard lock( m_Mutex );
        return m_Pending[Index( role )];
    }

    uint64_t Tracker::Started( const PipelineRole role ) const
    {
        const std::lock_guard lock( m_Mutex );
        return m_Started[Index( role )];
    }

    uint64_t Tracker::Finished( const PipelineRole role ) const
    {
        const std::lock_guard lock( m_Mutex );
        return m_Finished[Index( role )];
    }

    std::vector<InFlightBuild> Tracker::InFlight( const size_t max ) const
    {
        const std::lock_guard      lock( m_Mutex );
        std::vector<InFlightBuild> oldest;
        oldest.reserve( std::min( max, m_InFlight.size() ) );
        // Tickets rise with every start, so the map's order is the start order: the oldest first.
        for ( const auto& [ticket, build] : m_InFlight )
        {
            if ( oldest.size() == max )
                break;
            oldest.push_back( build );
        }
        return oldest;
    }

    void Tracker::WaitIdle()
    {
        std::unique_lock lock( m_Mutex );
        while ( m_Pending[0] != 0 || m_Pending[1] != 0 )
        {
            // The OS hears from the window's thread between two bounded waits (never under the lock: the hook
            // calls into the platform, which must not hold up a worker's OnFinished).
            lock.unlock();
            Core::KeepMainThreadAlive();
            lock.lock();
            m_Idle.wait_for( lock, Core::kKeepAlivePeriod );
        }
    }

    void Tracker::WaitUntil( const std::function<bool()>& done )
    {
        // @p done reads pipelines' own state (an atomic each), never this tracker, so it is asked OUTSIDE the
        // lock; an OnFinished between the question and the wait is caught by the bounded wait, whose bound is
        // also the longest the window's thread goes without telling the OS it lives.
        while ( !done() )
        {
            Core::KeepMainThreadAlive();
            std::unique_lock lock( m_Mutex );
            m_Idle.wait_for( lock, Core::kKeepAlivePeriod );
        }
    }

    void Tracker::RecordCallerBlock( const std::chrono::nanoseconds blocked )
    {
        const std::lock_guard lock( m_Mutex );
        m_CallerBlocked += blocked;
        if ( blocked > m_CallerBlockedMax )
            m_CallerBlockedMax = blocked;
    }

    Tracker::CallerCost Tracker::CallerBlocked() const
    {
        const std::lock_guard lock( m_Mutex );
        return { m_CallerBlocked, m_CallerBlockedMax };
    }

    void Tracker::RecordCompile( const std::string_view name, const std::chrono::nanoseconds took,
                                 const bool cacheHit )
    {
        const double          ms = std::chrono::duration<double, std::milli>( took ).count();
        const std::lock_guard lock( m_Mutex );
        ++m_CompileStats.Created;
        if ( cacheHit )
            ++m_CompileStats.CacheHit;
        if ( ms > m_CompileStats.SlowestMs )
        {
            m_CompileStats.SlowestMs = ms;
            m_CompileStats.Slowest   = std::string( name );
        }
    }

    Tracker::CompileTally Tracker::CompileStats() const
    {
        const std::lock_guard lock( m_Mutex );
        return m_CompileStats;
    }

    Tracker& Get()
    {
        static Tracker tracker;
        return tracker;
    }
} // namespace Desert::Graphic::PipelineBuilds
