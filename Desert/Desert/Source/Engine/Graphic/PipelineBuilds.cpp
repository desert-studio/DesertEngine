#include <Engine/Graphic/PipelineBuilds.hpp>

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

    void Tracker::Admit( const uint64_t ticket, std::function<void()> start )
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
                    m_WaitingForDriver.emplace_back( ticket, std::move( start ) );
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
                // The freed slot goes straight to the oldest waiting compile, so m_InDriver stays as it is.
                if ( m_WaitingForDriver.empty() )
                    --m_InDriver;
                else
                {
                    auto [waiting, start] = std::move( m_WaitingForDriver.front() );
                    m_WaitingForDriver.pop_front();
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
        if ( next )
            next();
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
        m_Idle.wait( lock, [this] { return m_Pending[0] == 0 && m_Pending[1] == 0; } );
    }

    void Tracker::WaitUntil( const std::function<bool()>& done )
    {
        // @p done reads pipelines' own state (an atomic each), never this tracker, so it is asked OUTSIDE the
        // lock; an OnFinished between the question and the wait is caught by the bounded wait.
        while ( !done() )
        {
            std::unique_lock lock( m_Mutex );
            m_Idle.wait_for( lock, std::chrono::milliseconds( 10 ) );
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

    Tracker& Get()
    {
        static Tracker tracker;
        return tracker;
    }
} // namespace Desert::Graphic::PipelineBuilds
