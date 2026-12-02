#pragma once

// HEADLESS CAPTURE (UE: the automation screenshot director — `--shot`, `--play`, `--camera`/`--look`, a
// `--shot-sequence`). What a capture run does to the editor frame by frame: queue the scene it names, start
// the world under `--play`, place the camera before the render, count the rendered frames and write the PNGs
// after it. The command line itself is Editor/Core/ShotOptions.hpp; this is the one thing that acts on it.
//
// A member of EditorLayer BY VALUE, declared after the modules it drives. It knows nothing of EditorLayer:
// whether the start-up is still loading crosses as an argument, and ending the process is the layer's act on
// the status Finish() returns.

#include "Editor/Core/ShotRecordGate.hpp"

#include <Engine/Core/Camera.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace Desert::Core
{
    class EditorCamera;
}
namespace Desert::Graphic
{
    class ImageReadback;
}

namespace Desert::Editor
{
    class PlaySession;
    class SceneFiles;
    class SceneWorkspace;
    class ViewportCapture;
    class ProfilerWindow;

    // THE ONE PLACEMENT. Both the `--camera`/`--look` capture path and the control channel's
    // `set Camera.Position` land here, through the editor's own view-axis-gizmo and F-focus gestures.
    // Two copies would drift.
    void PlaceEditorCamera( Desert::Core::EditorCamera& camera, const glm::vec3& position,
                            const glm::vec3& forward );

    class ShotDirector
    {
    public:
        ShotDirector( SceneWorkspace& workspace, SceneFiles& sceneFiles, PlaySession& play,
                      ViewportCapture& capture )
             : m_Workspace( workspace ), m_SceneFiles( sceneFiles ), m_Play( play ), m_Capture( capture )
        {
        }

        // Does the command line name a scene to capture? Then it, and not the project's default, is opened.
        [[nodiscard]] static bool NamesScene();
        // Queues the named scene for the deferred load. A scene that is not there ends a capture: the exit
        // status to close with is returned, and nothing is queued.
        [[nodiscard]] std::optional<int32_t> QueueScene();

        // IS THIS FRAME A FRAME OF THE CAPTURE? One verdict per frame (ShotRecordGate), taken by the layer once
        // this frame's deferred loads and resizes are applied and read by both halves below; false outside a
        // headless capture.
        [[nodiscard]] bool AdmitFrame( const ShotFrameConditions& frame );

        // `--play`: start the world (pinned to the capture's camera) on the first recorded frame.
        void BeginPlayIfDue( bool recordedFrame );
        // FIRST HALF: place the camera for the frame that is about to be rendered.
        void PlaceCamera( bool startupLoading );
        // What FrameRecorded holds for EndFrame: the frame's AdmitFrame verdict, the start-up state it was
        // rendered under, its identity in the capture, and its own pixels.
        // One image copied in the frame's own submission (Image2D::RecordReadbackInFrame or its raw twin):
        // complete once that frame's fence signals. Its size is the image's when it was recorded.
        struct FrameCopy
        {
            std::shared_ptr<Graphic::ImageReadback> Readback; // null: not wanted, or refused (Refusal says why)
            uint32_t                                Width  = 0;
            uint32_t                                Height = 0;
            std::string                             Refusal;
        };
        struct RecordedFrame
        {
            bool     Recorded        = false;
            bool     StartupLoading  = false;
            bool     ContentSettling = false;
            uint64_t GameFrame       = 0;  // FrameManager::GetGameFrameCount() of the tick that recorded it
            int32_t  SequenceIndex   = -1; // N of frame_N.png when this frame is written, else -1 (counted here, once)
            bool     LastFrame       = false; // the capture's last frame: `--shot` / `--shot-hdr` are written from it
            FrameCopy Pixels;     // the final image, RGBA8: the sequence PNG and `--shot` (WantsPixels)
            FrameCopy SceneColor; // view 0's linear capture, raw RGBA16F, pre-exposed: `--shot-hdr` (WantsSceneColor)
            float     PreExposure = 1.0f; // SceneRenderer::GetLinearCapturePreExposure of SceneColor's frame
        };

        // THIS FRAME'S RENDER IS RECORDED (end of the layer's update, game thread): the frame is counted HERE, once,
        // in the order the ticks run - a frame of the capture gets its sequence index, logged as
        // `[Shot] recorded frame_%05d (game frame G)` (the scenario runner's key) - and its record is held for the
        // layer's CaptureFramePresented, which enqueues the copy of its final image into this frame's own
        // submission (WantsPixels). Nothing is read back here.
        void FrameRecorded( bool recordedFrame, bool startupLoading, bool contentSettling, uint64_t gameFrame );
        // Whether @p frame writes a picture, so its final image must be copied in its own submission.
        [[nodiscard]] static bool WantsPixels( const RecordedFrame& frame );
        // Whether @p frame writes `--shot-hdr`, so view 0's linear capture must be copied in its own submission.
        [[nodiscard]] static bool WantsSceneColor( const RecordedFrame& frame );
        // THE FRAME'S RECORD, TAKEN WHEN THE FRAME ENDS (EditorLayer::CaptureFramePresented, OVERLAP-ON-3) and
        // carried by value to its presented notification: a frame presented on the render task is announced
        // after the NEXT update has recorded its own, so EndFrame never reads the record live. Empty when this
        // frame's update never reached FrameRecorded.
        [[nodiscard]] std::optional<RecordedFrame> TakePendingFrame();
        // THE END OF A FRAME OF THE CAPTURE, called once the frame is submitted and presented (the layer's
        // OnFramePresented): the --flight sample, then the frame's PNGs from ITS OWN copy (@p pending's Pixels,
        // never the live image); on the last frame the profiler dump and the --flight CSV are written and the
        // capture's status comes back to close with. A frame whose update never reached FrameRecorded counts
        // nothing. @p pending is the presented frame's record (TakePendingFrame at its end).
        [[nodiscard]] std::optional<int32_t> EndFrame( ProfilerWindow&                     profiler,
                                                       const std::optional<RecordedFrame>& pending );
        // A record the layer keeps for the capture (the --flight CSV) failed: the capture fails with it.
        void MarkFailed()
        {
            m_ShotFailed = true;
        }
        // Logs what the capture cost on the device and returns the process exit status.
        [[nodiscard]] int32_t Finish() const;

        // Whether the frame last admitted (this frame, once AdmitFrame ran) is recorded: the world's preview
        // clock moves only on such frames (EditorLayer::UpdateSceneFrame).
        [[nodiscard]] bool RecordingThisFrame() const
        {
            return m_Gate.Live();
        }

        // Rendered frames counted so far (the --flight row's clock).
        [[nodiscard]] int Frame() const
        {
            return m_ShotFrame;
        }

    private:
        // Counts a recorded frame of the capture (once, at FrameRecorded) into @p frame: its sequence index and
        // whether it is the last. False outside a capture, for a frame not recorded, and after the last frame.
        bool CountRenderedFrame( bool recordedFrame, RecordedFrame& frame );
        // No --camera / --look: point the editor camera so every placed mesh is in the picture (FrameBox).
        void FrameScene();

        SceneWorkspace&  m_Workspace;
        SceneFiles&      m_SceneFiles;
        PlaySession&     m_Play;
        ViewportCapture& m_Capture;

        // Which frames are frames of the capture — one verdict per frame, read by the world and the writer.
        ShotRecordGate m_Gate;
        int            m_ShotFrame        = 0;
        bool           m_ShotCameraPlaced = false;
        // Set when any PNG of this capture could not be written; becomes the process exit status.
        bool m_ShotFailed = false;

        // The frame FrameRecorded saw, until its frame ends: TakePendingFrame hands it on and clears it.
        std::optional<RecordedFrame> m_PendingFrame;
    };
} // namespace Desert::Editor
