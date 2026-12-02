#pragma once

// THE FRAME LOG OF A PLAY SESSION (WP-STRESS-FLY; UE: the CSV profiler's per-frame rows inside a named capture,
// FPSChart's hitch buckets). One row per frame of Play while a SEGMENT is open, written to editor.log in the
// format Editor/Core/FrameLogFormat.hpp states (read by scripts/Dev/fly_metrics.py), with one activation row per
// residency unit the world streamer finished on that frame: how far the camera was from the unit's box and
// whether the box was in view - the pop-in a flight is judged by.
//
// OWNED BY THE PLAY SESSION (PlaySession::FrameLog), because what it measures is the session's: its frames, its
// streamer, its clock. Two entries arm it and nothing else holds a copy of its data: the headless `--flight`
// capture (ShotDirector, segment kFlightSegment, plus its CSV) and the control channel's `frame-log begin|end|
// summary <segment>` (ControlService).
//
// THE ALIGNMENT. PlaySession calls OnFrame once a frame, after the streamer's tick and before the scene's update.
// What is known then about THIS frame (the streamer's report, the step the clock gave) starts a pending row;
// what is known only once the frame is over - its wall time, the GPU's frame bracket the profiler published, the
// pose the frame was rendered from (the active camera, before this frame's update moves it) - completes the
// pending row on the NEXT call. A row the session ended before completing is not written: an untimed frame is
// not a frame with a time of zero.
//
// PHASE. Flight = the clock offered the world a step this frame (inside a control `advance`, a recorded frame of
// `--flight`), hold = it offered none. A flight frame on which streaming held the world (WP12) stays flight: it
// is a frame the player waited through, and it belongs in the hitch number.

#include "Editor/Core/FrameLogFormat.hpp"

#include <Common/Core/Math/AABB.hpp>
#include <Common/Core/ResultStr.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Desert::Core
{
    class Camera;
    class WorldStreamer;
} // namespace Desert::Core

namespace Desert::Editor::Control
{
    enum class FrameLogAction; // ControlProtocol.hpp
} // namespace Desert::Editor::Control

namespace Desert::Editor
{
    class FrameLogRecorder
    {
    public:
        // The segment the `--flight` capture records into.
        static constexpr std::string_view kFlightSegment = "flight";

        // What PlaySession hands over each frame of the played scene.
        struct FrameInputs
        {
            float StepSeconds = 0.0f;  // what the frame's clock offered the world (0: a held frame)
            bool  WorldHeld   = false; // streaming held the world this frame (WP12): the step was not applied
            float StreamMs    = 0.0f;  // the streamer's tick, wall ms, measured around it by the caller
            // Null for a world that does not stream: no activation rows, zero records.
            const ::Desert::Core::WorldStreamer* Streamer = nullptr;
            // The scene's active camera BEFORE this frame's update: the pose the previous frame was rendered from.
            const ::Desert::Core::Camera* Camera = nullptr;
        };

        // Play began / ended: the frame count and the simulated clock restart; an open segment is ended (its end
        // line written, with a warning naming it) - a segment never spans two Play sessions.
        void OnPlayStarted();
        void OnPlayEnded();

        // Opens @p segment. Refused outside Play, while another segment is open, and for a name that is empty or
        // holds a space or a comma (the log line is space separated, the rows comma separated). @p csvPath: the
        // `--flight-csv` file End writes the segment's frame rows to (FrameLogFormat::kFrameColumns); empty =
        // none.
        [[nodiscard]] Common::BoolResultStr Begin( const std::string& segment, const std::string& csvPath = {} );
        // Closes the open segment: its end line, its CSV when Begin was given one, and its summary kept for
        // Summary. @p segment empty = whichever is open; a name that is not the open one is refused.
        [[nodiscard]] Common::BoolResultStr End( std::string_view segment = {} );
        // Logs a `[Flight] <segment>: …` paragraph of an ended (or the open) segment: frames, flight frames,
        // flight CPU p50 / p99 / max with the worst frame, activations and the nearest in-view one. @p segment
        // empty = the last one begun. Refused for a segment never begun.
        [[nodiscard]] Common::BoolResultStr Summary( std::string_view segment = {} ) const;
        // The control channel's `frame-log <action> [segment]`: Begin (no CSV), End or Summary.
        [[nodiscard]] Common::BoolResultStr Apply( Control::FrameLogAction action, const std::string& segment );

        [[nodiscard]] bool Recording() const
        {
            return m_Open.has_value();
        }

        void OnFrame( const FrameInputs& inputs );

    private:
        // An activation of the pending frame, with what the unit's box is (measured against the camera when the
        // row completes).
        struct PendingActivation
        {
            FrameLogFormat::ActivationRow     Row;
            std::optional<Common::Math::AABB> Box; // nullopt: an always-loaded unit, which has no box
        };
        struct PendingFrame
        {
            FrameLogFormat::FrameRow              Row;
            std::vector<PendingActivation>        Activations;
            std::chrono::steady_clock::time_point Started;
        };
        // What Summary reports of one segment.
        struct SegmentStats
        {
            std::string        Name;
            uint32_t           Frames          = 0;
            uint32_t           Flight          = 0;
            uint32_t           Activations     = 0;
            uint32_t           InView          = 0;     // activations whose box was in view
            float              NearestInViewCm = -1.0f; // of those with records; -1: none
            uint64_t           WorstFrame      = 0;     // the flight frame with the largest CPU time
            float              MaxFlightCpuMs  = 0.0f;  // its CPU time
            std::vector<float> FlightCpuMs;             // every flight frame's, in order (hitch median, summary)
            bool               Ended = false;
        };
        struct OpenSegment
        {
            SegmentStats             Stats;
            std::string              CsvPath;
            std::vector<std::string> CsvRows; // only when CsvPath is set
            float                    SavedProfilerWindow = 0.0f;
            bool                     CameraMissingLogged = false;
        };

        void                              Complete( PendingFrame& pending, const ::Desert::Core::Camera* camera );
        void                              LogHitchIfAny( uint64_t frame, float cpuMs );
        [[nodiscard]] PendingFrame        Start( const FrameInputs& inputs ) const;
        [[nodiscard]] const SegmentStats* Find( std::string_view segment ) const;

        bool                        m_Playing    = false;
        uint64_t                    m_PlayFrame  = 0;   // frames of this Play session so far
        double                      m_SimSeconds = 0.0; // simulated seconds this Play session applied
        std::optional<PendingFrame> m_Pending;
        std::optional<OpenSegment>  m_Open;
        std::vector<SegmentStats>   m_Ended; // this editor session's ended segments, in order (Summary)
    };
} // namespace Desert::Editor
