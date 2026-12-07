#include <Engine/Core/BootSequence.hpp>

#include <Engine/Core/MainThreadKeepAlive.hpp>

#include <Common/Core/Core.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <future>
#include <optional>
#include <utility>

namespace Desert::Core
{
    namespace
    {
        using BootClock = std::chrono::steady_clock;

        [[nodiscard]] double MsBetween( const BootClock::time_point from, const BootClock::time_point to )
        {
            return std::chrono::duration<double, std::milli>( to - from ).count();
        }
    } // namespace

    struct BootSequence::Impl
    {
        std::string                 Host;
        StartupProgress*            Progress = nullptr;
        std::vector<BootStep>       Steps;
        std::vector<BootStepTiming> Timings;
        std::size_t                 Current     = 0;
        bool                        StepStarted = false;
        bool                        Begun       = false;
        bool                        Closed      = false; // the progress was told the start is over
        BootClock::time_point       BootBegin{};
        BootClock::time_point       StepBegin{};
        double                      ElapsedMs = 0.0;
        // The worker step in flight. Its body runs on the pool; the main thread only polls it, so a read that
        // takes seconds costs the frame nothing.
        std::optional<std::future<Common::BoolResultStr>> Worker;
        // A refused step ends the sequence: it is not retried, and every later Advance returns the same error.
        std::optional<std::string> Failure;

        void BeginStep( const BootClock::time_point now )
        {
            const BootStep& step = Steps[Current];
            if ( !Begun )
            {
                Begun     = true;
                BootBegin = now;
            }
            StepStarted = true;
            StepBegin   = now;
            Timings.push_back( BootStepTiming{ .Label = step.Label } );
            SetMainThreadStep( step.Label );
            // An empty key: the step reports its own phases (a shader boot walks four of them).
            if ( Progress != nullptr && !step.PhaseKey.empty() )
            {
                if ( const auto begun = Progress->BeginPhase( step.PhaseKey ); !begun )
                    LOG_ERROR( "[{}/Startup] step '{}' could not begin its phase '{}': {}", Host, step.Label,
                               step.PhaseKey, begun.GetError() );
            }
            if ( step.Worker )
            {
                WorkerBody body = step.Worker;
                Worker =
                     Common::JobSystem::Get().Async( [body = std::move( body )]() noexcept { return body(); } );
            }
        }

        void EndStep( const BootClock::time_point now )
        {
            BootStepTiming& timing = Timings.back();
            timing.WallMs          = MsBetween( StepBegin, now );
            LOG_INFO( "[{}/Startup] stage {} '{}' took {:.1f} ms ({:.1f} ms into the boot)", Host, Current + 1,
                      timing.Label, timing.WallMs, MsBetween( BootBegin, now ) );
            StepStarted = false;
            ++Current;
        }

        void Close( const BootClock::time_point now )
        {
            if ( Closed )
                return;
            Closed    = true;
            ElapsedMs = Begun ? MsBetween( BootBegin, now ) : 0.0;
            if ( Progress != nullptr )
                Progress->Finish();
        }

        Common::ResultStr<bool> Fail( const std::string& error )
        {
            Failure = fmt::format( "boot step '{}' failed: {}", Steps[Current].Label, error );
            return Common::MakeError<bool>( *Failure );
        }
    };

    BootSequence::BootSequence( std::string host, StartupProgress* progress ) : m_Impl( std::make_unique<Impl>() )
    {
        m_Impl->Host     = std::move( host );
        m_Impl->Progress = progress;
    }

    BootSequence::~BootSequence()
    {
        // A worker body captures its host; the host does not outlive this object, so neither may the job.
        if ( m_Impl->Worker && m_Impl->Worker->valid() )
            m_Impl->Worker->wait();
    }

    void BootSequence::Add( BootStep step )
    {
        DESERT_VERIFY( static_cast<bool>( step.Sliced ) != static_cast<bool>( step.Worker ),
                       "a boot step has exactly one body, sliced or worker" );
        m_Impl->Steps.push_back( std::move( step ) );
    }

    Common::ResultStr<bool> BootSequence::Advance( const std::chrono::milliseconds budget )
    {
        Impl& impl = *m_Impl;
        if ( impl.Failure )
            return Common::MakeError<bool>( *impl.Failure );

        const BootClock::time_point deadline = BootClock::now() + budget;
        while ( impl.Current < impl.Steps.size() )
        {
            const BootClock::time_point start = BootClock::now();
            if ( !impl.StepStarted )
                impl.BeginStep( start );

            const BootStep& step = impl.Steps[impl.Current];
            if ( step.Worker )
            {
                // Polled, never waited on: the frame goes on while the pool reads.
                if ( impl.Worker->wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
                {
                    NoteMainThreadBeat();
                    return Common::MakeSuccess( false );
                }
                Common::BoolResultStr result = impl.Worker->get();
                impl.Worker.reset();
                NoteMainThreadBeat();
                if ( !result )
                    return impl.Fail( result.GetError() );
            }
            else
            {
                Common::ResultStr<StepState> result  = step.Sliced( deadline );
                const BootClock::time_point  after   = BootClock::now();
                BootStepTiming&              timing  = impl.Timings.back();
                const double                 sliceMs = MsBetween( start, after );
                timing.MainMs += sliceMs;
                timing.LongestSliceMs = std::max( timing.LongestSliceMs, sliceMs );
                NoteMainThreadBeat();
                if ( !result )
                    return impl.Fail( result.GetError() );
                if ( result.GetValue() == StepState::More )
                    return Common::MakeSuccess( false );
            }

            const BootClock::time_point now = BootClock::now();
            impl.EndStep( now );
            if ( impl.Current < impl.Steps.size() && now >= deadline )
                return Common::MakeSuccess( false );
        }

        impl.Close( BootClock::now() );
        return Common::MakeSuccess( true );
    }

    bool BootSequence::Finished() const
    {
        return !m_Impl->Failure && m_Impl->Current >= m_Impl->Steps.size();
    }

    std::string_view BootSequence::CurrentLabel() const
    {
        if ( m_Impl->Current >= m_Impl->Steps.size() )
            return {};
        return m_Impl->Steps[m_Impl->Current].Label;
    }

    std::size_t BootSequence::CurrentIndex() const
    {
        return m_Impl->Current;
    }

    std::size_t BootSequence::Count() const
    {
        return m_Impl->Steps.size();
    }

    const std::vector<BootStepTiming>& BootSequence::Timings() const
    {
        return m_Impl->Timings;
    }

    void BootSequence::LogSummary() const
    {
        const Impl& impl = *m_Impl;
        if ( impl.Timings.empty() )
        {
            LOG_WARN( "[{}/Startup] no stage ran. Either the host was torn down before its boot began or "
                      "nobody added a step to the boot.",
                      impl.Host );
            return;
        }

        const double elapsedMs = impl.Closed ? impl.ElapsedMs : MsBetween( impl.BootBegin, BootClock::now() );
        std::vector<BootStepTiming> ordered = impl.Timings;
        std::sort( ordered.begin(), ordered.end(),
                   []( const BootStepTiming& a, const BootStepTiming& b ) { return a.WallMs > b.WallMs; } );

        std::string lines;
        for ( const BootStepTiming& timing : ordered )
        {
            const double share = elapsedMs > 0.0 ? 100.0 * timing.WallMs / elapsedMs : 0.0;
            lines += fmt::format( "\n  {:>9.1f} ms  {:>5.1f}%  {} (main {:.1f} ms, longest slice {:.1f} ms)",
                                  timing.WallMs, share, timing.Label, timing.MainMs, timing.LongestSliceMs );
        }

        LOG_INFO( "[{}/Startup] {} stage(s) in {:.1f} ms, slowest first:{}", impl.Host, impl.Timings.size(),
                  elapsedMs, lines );
    }
} // namespace Desert::Core
