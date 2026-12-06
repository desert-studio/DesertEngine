#include "Editor/LevelEditor/FrameLogRecorder.hpp"
#include "Editor/Core/Control/ControlProtocol.hpp"

#include <Common/Core/Logger.hpp>
#include <Common/Core/Profiler.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/Core/Frustum.hpp>
#include <Engine/Core/Serialize/WorldPartitionResidencyRules.hpp>
#include <Engine/Core/WorldStreamer.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace Desert::Editor
{
    namespace
    {
        using FrameLogFormat::ActivationRow;
        using FrameLogFormat::FrameRow;
        using FrameLogFormat::Phase;

        // NEAREST RANK: the smallest value with at least p % of the sample at or below it. No interpolation, so a
        // reported percentile is a frame that happened and can be found among the frame lines. @p sorted ascending
        // and non-empty.
        [[nodiscard]] float Percentile( const std::vector<float>& sorted, const double percent )
        {
            const double      rank = std::ceil( percent / 100.0 * static_cast<double>( sorted.size() ) );
            const std::size_t index =
                 static_cast<std::size_t>( std::clamp( rank, 1.0, static_cast<double>( sorted.size() ) ) ) - 1;
            return sorted[index];
        }

        // Camera to box, cm; 0 inside.
        [[nodiscard]] float DistanceToBox( const glm::vec3& point, const Common::Math::AABB& box )
        {
            const glm::vec3 nearest = glm::clamp( point, box.Min, box.Max );
            return glm::length( point - nearest );
        }

        // The csv part of a frame line: the CSV file and the log carry one schema (FrameLogFormat::kFrameColumns).
        [[nodiscard]] std::string CsvRow( std::string_view segment, const FrameRow& row )
        {
            const std::string line = FrameLogFormat::FrameLine( segment, row );
            const std::size_t prefix =
                 FrameLogFormat::kTag.size() + std::string_view( " frame " ).size() + segment.size() + 1;
            return line.substr( prefix );
        }

        [[nodiscard]] Common::BoolResultStr CheckSegmentName( const std::string& segment )
        {
            if ( segment.empty() )
                return Common::MakeError<bool>( "a frame-log segment needs a name" );
            if ( segment.find_first_of( " ,\t\r\n" ) != std::string::npos )
                return Common::MakeError<bool>( std::format(
                     "frame-log segment '{}': a name holds no space and no comma (the lines are space separated, "
                     "the rows comma separated)",
                     segment ) );
            return Common::MakeSuccess( true );
        }
    } // namespace

    void FrameLogRecorder::OnPlayStarted()
    {
        m_Playing    = true;
        m_PlayFrame  = 0;
        m_SimSeconds = 0.0;
        m_Pending.reset();
    }

    void FrameLogRecorder::OnPlayEnded()
    {
        if ( m_Open )
        {
            LOG_WARN( "[FrameLog] segment '{}' was still open when Play ended; it ends here", m_Open->Stats.Name );
            if ( const auto ended = End(); !ended )
                LOG_ERROR( "[FrameLog] {}", ended.GetError() );
        }
        m_Playing = false;
        m_Pending.reset();
    }

    Common::BoolResultStr FrameLogRecorder::Begin( const std::string& segment, const std::string& csvPath )
    {
        if ( auto named = CheckSegmentName( segment ); !named )
            return named;
        if ( !m_Playing )
            return Common::MakeError<bool>( std::format(
                 "frame-log begin '{}': a frame log records frames of Play; press Play first", segment ) );
        if ( m_Open )
            return Common::MakeError<bool>( std::format(
                 "frame-log begin '{}': segment '{}' is still open; end it first", segment, m_Open->Stats.Name ) );

        OpenSegment open;
        open.Stats.Name = segment;
        open.CsvPath    = csvPath;
        // A ZERO AVERAGING WINDOW: the profiler publishes every frame, so the GPU bracket and the scope rows read
        // on frame k+1 are frame k's (the hitch line's top scopes). Restored by End: the window is a display
        // setting.
        Common::Profiling::Profiler& profiler = Common::Profiling::Profiler::Get();
        open.SavedProfilerWindow              = profiler.AvgWindowSeconds();
        profiler.AvgWindowSeconds()           = 0.0f;
        m_Open                                = std::move( open );
        // The frame in progress started before the segment: it is not one of its rows.
        m_Pending.reset();
        LOG_INFO( "{}", FrameLogFormat::BeginLine( segment ) );
        return Common::MakeSuccess( true );
    }

    Common::BoolResultStr FrameLogRecorder::End( const std::string_view segment )
    {
        if ( !m_Open )
            return Common::MakeError<bool>( std::format( "frame-log end '{}': no segment is open", segment ) );
        if ( !segment.empty() && segment != m_Open->Stats.Name )
            return Common::MakeError<bool>(
                 std::format( "frame-log end '{}': the open segment is '{}'", segment, m_Open->Stats.Name ) );

        OpenSegment open = std::move( *m_Open );
        m_Open.reset();
        m_Pending.reset(); // its frame is not over: untimed, so not written
        Common::Profiling::Profiler::Get().AvgWindowSeconds() = open.SavedProfilerWindow;

        open.Stats.Ended = true;
        LOG_INFO( "{}", FrameLogFormat::EndLine( open.Stats.Name, open.Stats.Frames, open.Stats.Flight,
                                                 open.Stats.Activations ) );
        Common::BoolResultStr written = Common::MakeSuccess( true );
        if ( !open.CsvPath.empty() )
        {
            std::string csv = std::string( FrameLogFormat::kFrameColumns ) + "\n";
            for ( const std::string& row : open.CsvRows )
                csv += row + "\n";
            if ( const auto wrote = Common::Utils::FileSystem::WriteContentToFileAtomic( open.CsvPath, csv );
                 !wrote )
                written =
                     Common::MakeError<bool>( std::format( "frame-log segment '{}': the CSV was not written to "
                                                           "'{}': {}",
                                                           open.Stats.Name, open.CsvPath, wrote.GetError() ) );
        }
        m_Ended.push_back( std::move( open.Stats ) );
        return written;
    }

    const FrameLogRecorder::SegmentStats* FrameLogRecorder::Find( const std::string_view segment ) const
    {
        if ( m_Open && ( segment.empty() || segment == m_Open->Stats.Name ) )
            return &m_Open->Stats;
        for ( auto it = m_Ended.rbegin(); it != m_Ended.rend(); ++it )
            if ( segment.empty() || segment == it->Name )
                return &*it;
        return nullptr;
    }

    Common::BoolResultStr FrameLogRecorder::Apply( const Control::FrameLogAction action, const std::string& segment )
    {
        switch ( action )
        {
            case Control::FrameLogAction::Begin:
                return Begin( segment );
            case Control::FrameLogAction::End:
                return End( segment );
            case Control::FrameLogAction::Summary:
                return Summary( segment );
        }
        return Common::MakeError<bool>( std::string( "frame-log: an action this recorder does not know" ) );
    }

    Common::BoolResultStr FrameLogRecorder::Summary( const std::string_view segment ) const
    {
        const SegmentStats* stats = Find( segment );
        if ( stats == nullptr )
            return Common::MakeError<bool>(
                 std::format( "frame-log summary '{}': no such segment was begun in this session", segment ) );

        std::string cpu = "no flight frame";
        if ( !stats->FlightCpuMs.empty() )
        {
            std::vector<float> sorted = stats->FlightCpuMs;
            std::sort( sorted.begin(), sorted.end() );
            cpu = std::format( "flight CPU p50 {:.2f} / p99 {:.2f} / max {:.2f} ms (frame {})",
                               Percentile( sorted, 50.0 ), Percentile( sorted, 99.0 ), sorted.back(),
                               stats->WorstFrame );
        }
        const std::string nearest = stats->NearestInViewCm < 0.0f ? std::string( "none in view" )
                                                                  : std::format( "nearest in view {:.1f} m",
                                                                                 stats->NearestInViewCm / 100.0f );
        LOG_INFO( "[Flight] {}{}: {} frame(s), {} flight; {}; {} activation(s), {} in view, {}", stats->Name,
                  stats->Ended ? "" : " (open)", stats->Frames, stats->Flight, cpu, stats->Activations,
                  stats->InView, nearest );
        return Common::MakeSuccess( true );
    }

    FrameLogRecorder::PendingFrame FrameLogRecorder::Start( const FrameInputs& inputs ) const
    {
        PendingFrame pending;
        pending.Started   = std::chrono::steady_clock::now();
        FrameRow& row     = pending.Row;
        row.Frame         = m_PlayFrame;
        row.Kind          = inputs.StepSeconds > 0.0f ? Phase::Flight : Phase::Hold;
        row.SimSeconds    = m_SimSeconds;
        row.StreamMs      = inputs.StreamMs;
        row.AssetGpuBytes = Graphic::ResourceLedger::Take().BytesForOwner( Graphic::ResourceOwner::AssetService );
        if ( inputs.Streamer == nullptr )
            return pending;

        const ::Desert::Core::WorldStreamer::TickReport& report = inputs.Streamer->LastTick();
        const ::Desert::Core::Rules::WorldPartitionPlan& plan   = inputs.Streamer->Plan();
        row.ActivationMs                              = static_cast<float>( report.ActivationMs );
        row.LiveRecords                               = static_cast<uint32_t>( report.LiveRecords );
        row.LoadsInFlight                             = static_cast<uint32_t>( report.LoadsInFlight );
        row.UnitsActivated                            = static_cast<uint32_t>( report.Tick.Completed.size() );
        const std::size_t unitCount                   = ::Desert::Core::Rules::ResidencyUnitCount( plan );
        for ( const ::Desert::Core::Rules::ActivationDone& done : report.Tick.Completed )
        {
            if ( done.Unit >= unitCount )
            {
                LOG_ERROR( "[FrameLog] Play frame {}: activated unit {} is not a unit of the streamed plan ({} "
                           "units); its row is not written",
                           m_PlayFrame, done.Unit, unitCount );
                continue;
            }
            PendingActivation activation;
            activation.Row.Frame   = m_PlayFrame;
            activation.Row.Unit    = ::Desert::Core::Rules::DescribeResidencyUnit( plan, done.Unit );
            activation.Row.Records = static_cast<uint32_t>( done.Records );
            activation.Row.Ms      = static_cast<float>( done.Ms );
            if ( done.Unit >= plan.AlwaysLoaded.size() )
            {
                const ::Desert::Core::Rules::PlannedCell& cell = plan.Cells[done.Unit - plan.AlwaysLoaded.size()];
                activation.Box =
                     Common::Math::AABB{ glm::vec3( cell.Bounds.MinX, cell.Height.MinY, cell.Bounds.MinZ ),
                                         glm::vec3( cell.Bounds.MaxX, cell.Height.MaxY, cell.Bounds.MaxZ ) };
            }
            pending.Activations.push_back( std::move( activation ) );
        }
        return pending;
    }

    void FrameLogRecorder::LogHitchIfAny( const uint64_t frame, const float cpuMs )
    {
        // UE `stat hitches`: a flight frame over kHitchFactor x the segment's flight median so far, with its
        // largest self rows and the frame thread's unnamed time. The window is one frame (Begin), so the
        // profiler's rows are this frame's.
        const std::vector<float>& flight = m_Open->Stats.FlightCpuMs;
        if ( flight.size() < 2 )
            return;
        std::vector<float> sorted = flight;
        const auto         mid    = sorted.begin() + static_cast<std::ptrdiff_t>( sorted.size() / 2 );
        std::nth_element( sorted.begin(), mid, sorted.end() );
        const double medianMs = *mid;
        if ( cpuMs <= Common::Profiling::kHitchFactor * medianMs )
            return;

        const Common::Profiling::Profiler&                 profiler = Common::Profiling::Profiler::Get();
        std::vector<const Common::Profiling::ScopeResult*> rows;
        for ( const Common::Profiling::ScopeResult& scope : profiler.LastFrame() )
            if ( scope.SelfMs > 0.0 )
                rows.push_back( &scope );
        const std::size_t topCount = std::min<std::size_t>( rows.size(), Common::Profiling::kHitchTopScopes );
        std::partial_sort( rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>( topCount ), rows.end(),
                           []( const auto* a, const auto* b ) { return a->SelfMs > b->SelfMs; } );
        std::string top;
        for ( std::size_t i = 0; i < topCount; ++i )
            top += std::format( "{}{} {:.3f}", i == 0 ? "" : ", ", std::string_view( rows[i]->Name ),
                                rows[i]->SelfMs );
        const double unnamedMs = std::max( 0.0, profiler.LastFrameMs() - profiler.LastFrameNamedMs() );
        LOG_INFO(
             "[Hitch] {} frame {}: {:.3f} ms = {:.2f}x flight median {:.3f} ms; frame thread unnamed {:.3f} ms; "
             "top self: {}",
             m_Open->Stats.Name, frame, cpuMs, cpuMs / medianMs, medianMs, unnamedMs, top );
    }

    void FrameLogRecorder::Complete( PendingFrame& pending, const ::Desert::Core::Camera* const camera )
    {
        OpenSegment&  open  = *m_Open;
        SegmentStats& stats = open.Stats;
        FrameRow&     row   = pending.Row;
        row.CpuMs = std::chrono::duration<float, std::milli>( std::chrono::steady_clock::now() - pending.Started )
                         .count();
        // The GPU frame bracket the profiler resolved for this frame; -1 when GPU timing is off (never a 0 that
        // would read as a free frame).
        row.GpuMs = -1.0f;
        if ( Common::Profiling::Profiler& profiler = Common::Profiling::Profiler::Get(); profiler.GpuEnabled() )
            for ( const Common::Profiling::ScopeResult& scope : profiler.LastFrame() )
                if ( scope.Name == Common::Profiling::kGpuFrameTotalScope )
                    row.GpuMs = static_cast<float>( scope.GpuMs );

        std::optional<::Desert::Core::Frustum> frustum;
        if ( camera != nullptr )
        {
            row.Camera = camera->GetPosition();
            frustum    = camera->GetFrustum();
        }
        else if ( !pending.Activations.empty() && !open.CameraMissingLogged )
        {
            // Said once a segment: every activation of such a frame is written with no distance and out of view.
            LOG_ERROR( "[FrameLog] segment '{}', Play frame {}: the played scene has no active camera, so its "
                       "activations carry no distance (-1) and no view",
                       stats.Name, row.Frame );
            open.CameraMissingLogged = true;
        }

        ++stats.Frames;
        if ( row.Kind == Phase::Flight )
        {
            ++stats.Flight;
            if ( stats.FlightCpuMs.empty() || row.CpuMs > stats.MaxFlightCpuMs )
            {
                stats.MaxFlightCpuMs = row.CpuMs;
                stats.WorstFrame     = row.Frame;
            }
            stats.FlightCpuMs.push_back( row.CpuMs );
            LogHitchIfAny( row.Frame, row.CpuMs );
        }
        LOG_INFO( "{}", FrameLogFormat::FrameLine( stats.Name, row ) );
        if ( !open.CsvPath.empty() )
            open.CsvRows.push_back( CsvRow( stats.Name, row ) );

        for ( PendingActivation& activation : pending.Activations )
        {
            ActivationRow& out = activation.Row;
            if ( activation.Box && frustum )
            {
                out.DistanceCm = DistanceToBox( row.Camera, *activation.Box );
                out.InView     = frustum->Intersects( *activation.Box );
            }
            else
            {
                out.DistanceCm = -1.0f; // an always-loaded unit has no box; without a camera there is no distance
                out.InView     = false;
            }
            ++stats.Activations;
            if ( out.InView )
            {
                ++stats.InView;
                if ( out.Records > 0 &&
                     ( stats.NearestInViewCm < 0.0f || out.DistanceCm < stats.NearestInViewCm ) )
                    stats.NearestInViewCm = out.DistanceCm;
            }
            LOG_INFO( "{}", FrameLogFormat::ActivationLine( stats.Name, out ) );
        }
    }

    void FrameLogRecorder::OnFrame( const FrameInputs& inputs )
    {
        if ( !m_Playing )
            return;
        if ( m_Open && m_Pending )
            Complete( *m_Pending, inputs.Camera );
        m_Pending.reset();
        if ( m_Open )
            m_Pending = Start( inputs );
        if ( !inputs.WorldHeld )
            m_SimSeconds += inputs.StepSeconds;
        ++m_PlayFrame;
    }
} // namespace Desert::Editor
