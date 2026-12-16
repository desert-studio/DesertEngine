#pragma once

// FRAME LOG LINE FORMAT (WP-STRESS-FLY): the one contract between the editor's FrameLogRecorder (writer) and
// scripts/Dev/fly_metrics.py (reader). Pure: no engine state, no I/O. A frame log is a run of editor.log lines:
//
//   [FrameLog] begin <segment> v1 <FrameColumns>
//   [FrameLog] frame <segment> <FrameRow csv>
//   [FrameLog] activation <segment> <ActivationRow csv>
//   [FrameLog] end <segment> frames <n> flight <n> activations <n>
//
// Reference: UE CSV profiler (CsvProfiler.cpp, one row per frame, named capture segments) and FPSChart hitch
// buckets. The CPU frame time is the rendered frame's game+render wall time, ms; GPU is the profiler's resolved ms.
// Phase "flight" = a frame stepped inside a control `advance` (the world moved by 1/60 s); "hold" = any other frame
// (a shot, a wait): hold frames never enter the hitch number.

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include <glm/vec3.hpp>

namespace Desert::Editor::FrameLogFormat
{
    inline constexpr std::string_view kTag     = "[FrameLog]";
    inline constexpr std::string_view kVersion = "v1";

    enum class Phase : uint8_t
    {
        Flight,
        Hold,
    };

    [[nodiscard]] inline constexpr std::string_view PhaseName( Phase phase ) noexcept
    {
        return phase == Phase::Flight ? "flight" : "hold";
    }

    // One rendered frame of a segment.
    struct FrameRow
    {
        uint64_t  Frame = 0;                 // editor frame number
        Phase     Kind  = Phase::Hold;
        double    SimSeconds = 0.0;          // simulated seconds since Play
        glm::vec3 Camera{ 0.0f };            // the Play view camera, world cm
        float     CpuMs = 0.0f;
        float     GpuMs = 0.0f;
        float     StreamMs = 0.0f;           // WorldStreamer tick
        float     ActivationMs = 0.0f;       // TickReport::ActivationMs
        uint32_t  LiveRecords = 0;
        uint32_t  LoadsInFlight = 0;
        uint32_t  UnitsActivated = 0;        // ResidencyTick::Completed.size()
        uint64_t  AssetGpuBytes = 0;
    };

    inline constexpr std::string_view kFrameColumns =
        "frame,phase,sim_s,x,y,z,cpu_ms,gpu_ms,stream_ms,activation_ms,live_records,loads_in_flight,units_activated,"
        "asset_gpu_bytes";

    // One residency unit whose activation completed this frame, measured against this frame's view.
    struct ActivationRow
    {
        uint64_t    Frame = 0;
        std::string Unit;                    // Rules::DescribeResidencyUnit, e.g. "G0L0(12,-3)DL0", "A2"
        uint32_t    Records = 0;
        float       DistanceCm = 0.0f;       // camera to the unit's bounds box (0 inside); AlwaysLoaded: -1
        bool        InView = false;          // the unit's box intersects the view frustum (Core::Frustum)
        float       Ms = 0.0f;               // ActivationDone::Ms
    };

    inline constexpr std::string_view kActivationColumns = "frame,unit,records,distance_cm,in_view,ms";

    [[nodiscard]] inline std::string BeginLine( std::string_view segment )
    {
        return std::string( kTag ) + " begin " + std::string( segment ) + " " + std::string( kVersion ) + " " +
               std::string( kFrameColumns );
    }

    [[nodiscard]] inline std::string FrameLine( std::string_view segment, const FrameRow& r )
    {
        char buf[384];
        std::snprintf( buf, sizeof( buf ), "%llu,%s,%.4f,%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%llu",
                       static_cast<unsigned long long>( r.Frame ), PhaseName( r.Kind ).data(), r.SimSeconds,
                       r.Camera.x, r.Camera.y, r.Camera.z, r.CpuMs, r.GpuMs, r.StreamMs, r.ActivationMs,
                       r.LiveRecords, r.LoadsInFlight, r.UnitsActivated,
                       static_cast<unsigned long long>( r.AssetGpuBytes ) );
        return std::string( kTag ) + " frame " + std::string( segment ) + " " + buf;
    }

    // The unit name may hold commas (DescribeResidencyUnit writes names like G0L0(12,-3)); it is written as is, not
    // escaped. The reader takes the fields by position: the first is the frame, the last four are records,
    // distance, in-view and ms, and everything between them is the unit name (scripts/Dev/fly_metrics.py).
    [[nodiscard]] inline std::string ActivationLine( std::string_view segment, const ActivationRow& r )
    {
        char buf[256];
        std::snprintf( buf, sizeof( buf ), "%llu,%s,%u,%.1f,%d,%.3f", static_cast<unsigned long long>( r.Frame ),
                       r.Unit.c_str(), r.Records, r.DistanceCm, r.InView ? 1 : 0, r.Ms );
        return std::string( kTag ) + " activation " + std::string( segment ) + " " + buf;
    }

    [[nodiscard]] inline std::string EndLine( std::string_view segment, uint32_t frames, uint32_t flight,
                                              uint32_t activations )
    {
        return std::string( kTag ) + " end " + std::string( segment ) + " frames " + std::to_string( frames ) +
               " flight " + std::to_string( flight ) + " activations " + std::to_string( activations );
    }
} // namespace Desert::Editor::FrameLogFormat
