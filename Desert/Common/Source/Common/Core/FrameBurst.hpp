#pragma once
// A frame burst: ONE control request that renders consecutive frames on a fixed step and writes one image per pose
// (UE Movie Render Queue: fixed time step, the camera evaluated per rendered frame, warm-up frames, every frame
// written; MoviePipelineDeferredPasses / UMoviePipelineAntiAliasingSetting::TemporalSampleCount for the hold).
//
// The wire shape is the `frames` request of the control channel plus the fields below:
//   {"id":1,"op":"frames","value":[K],"series":"<dir>/<stem>","hold":S,"warmup":W}
// A request without "series" is the plain wait it always was (value = frames to wait for). With "series":
//   1. the viewport's views are cut (history reset, jitter index 0 - the same cut a placed pose makes);
//   2. W warm-up frames render at the start pose; nothing moves, nothing is written; one of them settles the views'
//      exposure (SceneRenderer::SettleExposure, UE bResetExposure): the clock is held, so the eye adapted in none of
//      them, and the first pose starts at the exposure the warmed-up frames measure, not the cut's;
//   3. K poses follow. Each pose renders S frames in a row; the camera drive (Camera.Spin / Glide / Tilt) and the
//      world's clock (the preview clock while editing; one fixed play step in a Play the channel drives) advance
//      ONCE, on the pose's first frame, and hold for its other S - 1 frames (a path-traced pose accumulates S
//      frames of samples); the pose's LAST frame is written to "<dir>/<stem>_<i>.png", i = 0..K-1;
//   4. the request is answered when the K-th image is on disk.
// Every frame of the burst is counted: no frame renders between two of them, so two plays of one burst give the same
// images. Errors are values: a malformed request is refused at parse with the reason, never clamped.
//
// Shared by the editor (Editor/Source/Editor/Core/Control/ControlProtocol.hpp parses, ControlService runs) and
// DesertCtl (Tools/DesertCtl/Source/Main.cpp writes); the field names and bounds live here only.

#include <cstdint>
#include <string>
#include <string_view>

namespace Common
{
    struct FrameBurst
    {
        static constexpr std::string_view kSeriesField = "series";
        static constexpr std::string_view kHoldField   = "hold";
        static constexpr std::string_view kWarmupField = "warmup";

        static constexpr uint32_t kMaxPoses        = 256;  // images one burst writes
        static constexpr uint32_t kMaxHold         = 256;  // frames per pose (path tracing: 4096 spp at 64 paths/frame = 64)
        static constexpr uint32_t kMaxWarmup       = 600;  // frames before the first pose
        static constexpr uint32_t kDefaultHold     = 1;
        static constexpr uint32_t kDefaultWarmup   = 0;

        std::string Series;                  // "<dir>/<stem>": image i is Series + "_" + i + ".png"
        uint32_t    Poses  = 0;              // K, from "value", 1..kMaxPoses
        uint32_t    Hold   = kDefaultHold;   // S, 1..kMaxHold
        uint32_t    Warmup = kDefaultWarmup; // W, 0..kMaxWarmup

        /// Frames the burst renders after the cut: W + K * S.
        [[nodiscard]] constexpr uint32_t TotalFrames() const { return Warmup + Poses * Hold; }

        /// The pose a burst frame belongs to (frame counted from 0 after the cut); -1 inside the warm-up.
        [[nodiscard]] constexpr int32_t PoseOfFrame( uint32_t frame ) const
        {
            return frame < Warmup ? -1 : static_cast<int32_t>( ( frame - Warmup ) / Hold );
        }

        /// True on the frame where the camera drive and the world's clock advance (a pose's first frame).
        [[nodiscard]] constexpr bool AdvancesOn( uint32_t frame ) const
        {
            return frame >= Warmup && ( frame - Warmup ) % Hold == 0;
        }

        /// True on the frame whose exposure lands on its own measured luminance: @p readbackLag frames (the frames
        /// in flight the CPU pre-exposure reads the adapted luminance back after) before the warm-up's last frame,
        /// so every pose renders at the settled exposure AND the pre-exposure that follows it. A warm-up no longer
        /// than the lag (none included): no frame - the cut's own snap on burst frame 0 is the earliest settle.
        [[nodiscard]] constexpr bool SettlesExposureOn( uint32_t frame, uint32_t readbackLag ) const
        {
            return Warmup > readbackLag && frame == Warmup - 1 - readbackLag;
        }

        /// True on the frame whose image is written (a pose's last frame).
        [[nodiscard]] constexpr bool WritesOn( uint32_t frame ) const
        {
            return frame >= Warmup && ( frame - Warmup ) % Hold == Hold - 1;
        }

        /// The image path of pose @p pose.
        [[nodiscard]] std::string ImagePath( uint32_t pose ) const { return Series + "_" + std::to_string( pose ) + ".png"; }

        /// Empty when the burst is valid, else the reason (the parse error text, without the op name).
        [[nodiscard]] std::string_view Invalid() const
        {
            if ( Series.empty() )
                return "'series' names the images' path and stem, '<dir>/<stem>'";
            if ( Poses < 1 || Poses > kMaxPoses )
                return "'value' with 'series' is the number of poses, 1 to 256";
            if ( Hold < 1 || Hold > kMaxHold )
                return "'hold' is the frames per pose, 1 to 256";
            if ( Warmup > kMaxWarmup )
                return "'warmup' is the frames before the first pose, 0 to 600";
            return {};
        }
    };
} // namespace Common
