#include "Editor/LevelEditor/ShotDirector.hpp"

#include "Editor/Core/CommandLine.hpp"
#include "Editor/Core/FlightRules.hpp"
#include "Editor/Core/ShotOptions.hpp"
#include "Editor/Core/ViewportCameraProperties.hpp"
#include "Editor/LevelEditor/PlaySession.hpp"
#include "Editor/LevelEditor/ProfilerWindow.hpp"
#include "Editor/LevelEditor/SceneFiles.hpp"
#include "Editor/LevelEditor/ScenePrimitiveBounds.hpp"
#include "Editor/LevelEditor/SceneWorkspace.hpp"
#include "Editor/LevelEditor/ViewportCapture.hpp"

#include <Common/Core/Logger.hpp>
#include <Common/Core/Profiler.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Geometry/MeshBounds.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <cstdio>
#include <filesystem>
#include <string>
#include <Engine/Graphic/SceneRenderer.hpp>

namespace Desert::Editor
{
    // THE ONE PLACEMENT. Both the `--camera`/`--look` capture path and the control channel's
    // `set Camera.Position` land here, which is the rule the protocol states for a property write: the
    // value goes into the same setter the widget calls, so there is one route into the camera and two ways
    // to reach it. Two copies of this would drift the day one of them learned about roll.
    //
    // SnapToDirection + Focus are the EDITOR'S OWN gestures — the clickable view-axis gizmo and F-focus —
    // and that is what makes this the same path a person's hands take rather than a private back door.
    // Focus backs the camera off along the current view direction by the framing distance, so aiming one
    // framing distance ahead is what lands it exactly on the position asked for; the two uses of that
    // distance are one named constant for that reason.
    void PlaceEditorCamera( Desert::Core::EditorCamera& camera, const glm::vec3& position,
                            const glm::vec3& forward )
    {
        // A COPY, TAKEN BEFORE THE CAMERA MOVES. A caller may hand over the camera's own eye (Camera.Spin passes
        // camera->GetPosition(), a reference to m_Position), and SnapToDirection orbits m_Position about the old
        // focal point: read after it, the position asked for was the orbited one, and Camera.Spin swung the eye
        // round a circle of kViewportCameraFramingDistance (8.7 cm a frame at 1 degree) instead of turning it in
        // place - every cache keyed on the eye's position (the displaced landscape's virtual shadow pages, the
        // shadow LOD keys, the cloud shadow's sample count) was rebuilt on every frame of a "turn".
        const glm::vec3 at = position;
        camera.SnapToDirection( glm::normalize( forward ) );
        camera.Focus( ViewportCameraFocalPoint( at, forward ), kViewportCameraFramingDistance );
        // EXACTLY THERE. Focus backs off along the orbit's own forward, rebuilt from yaw and pitch, which is the
        // asked direction only to within float rounding, so the eye landed an ulp or two off - and an ulp is a
        // new key for every cache the eye's position enters. The same pose with the eye pinned to the asked
        // point (RestorePose also drops a fly's leftover glide, m_LocationDelta, which would carry it off).
        Desert::Core::EditorCamera::Pose pose = camera.CapturePose();
        pose.Position                         = at;
        camera.RestorePose( pose );
    }

    bool ShotDirector::NamesScene()
    {
        return !ShotOptions::Get().Scene.empty();
    }

    std::optional<int32_t> ShotDirector::QueueScene()
    {
        const auto& shot = ShotOptions::Get();
        // In CAPTURE mode a `--scene` that is not there is fatal, not something to carry on past.
        // The scene loader already logs and leaves the current scene standing, which is right for an
        // editor and wrong for a capture: the run would go on to write PNGs named after the scene
        // that was asked for, holding the picture of a different one. That is worse than no evidence,
        // because it looks exactly like evidence. Interactive `--scene` keeps the old behaviour.
        //
        // The RULE itself lives in Editor/Core/CommandLine.hpp as a pure function taking the existence
        // as a parameter, so it is asserted by a test rather than only observable by launching the
        // editor at a path that is not there. This call site supplies the filesystem it cannot.
        //
        // A relative `--scene` is PROJECT content, so it is read off the project's directory
        // (FPaths::ProjectDir), never off the working directory — the editor may be started from any
        // folder. An absolute path is taken as given (operator/ keeps an absolute right-hand side).
        const std::filesystem::path scenePath = Common::Constants::Path::ProjectDir() / shot.Scene;
        const auto verdict = ValidateSceneForCapture( shot, std::filesystem::exists( scenePath ) );
        if ( !verdict.IsSuccess() )
        {
            LOG_ERROR( "[Shot] {} (looked for '{}')", verdict.GetError(), scenePath.string() );
            // NOT std::exit(). The job system's workers are already running by the time this line is
            // reached, and exit() runs static destructors under them: nine threads threw
            // "recursive_mutex lock failed: Invalid argument" and the process aborted with 134. A
            // status of 134 says "the engine crashed", not "the scene you asked for is missing" — the
            // caller reading it learns the wrong thing. Ask for an ordered close with the real status;
            // Run() then draws no frames and teardown happens exactly as on a normal quit.
            return 2;
        }
        m_SceneFiles.RequestLoad( Common::Filepath( scenePath ) );
        return std::nullopt;
    }

    bool ShotDirector::AdmitFrame( const ShotFrameConditions& frame )
    {
        if ( !ShotOptions::Get().Active() )
            return false;
        const bool wasRecording = m_Gate.Recording();
        const bool recorded     = m_Gate.Admit( frame );
        if ( recorded && !wasRecording )
        {
            // What every view integrated over the start-up frames - frame indices, reprojected histories,
            // exposure, particles - is cut before the first recorded frame renders, so frame 1 of the sequence
            // follows the same history on every run however many frames the start-up took.
            size_t views = 0;
            if ( const auto& scene = m_Workspace.ActiveScene() )
            {
                views = scene->GetViewCount();
                for ( size_t view = 0; view < views; ++view )
                {
                    if ( auto* renderer = scene->GetViewRenderer( view ) )
                    {
                        renderer->ResetTemporalHistory();
                    }
                }
            }
            LOG_INFO( "[Shot] recording from this frame on at {}x{}: the splash is gone, the content has settled "
                      "(no texture read, cook or upload in flight) and the viewport held its size {} frame(s); "
                      "temporal history reset on {} view(s)",
                      m_Gate.RecordWidth(), m_Gate.RecordHeight(), ShotRecordGate::kStableFrames, views );
        }
        return recorded;
    }

    void ShotDirector::BeginPlayIfDue( const bool recordedFrame )
    {
        // Screenshot mode, `--play`: start the world before the first frame that will be counted.
        //
        // Through m_Play.Play(), the same entry the toolbar's Play button uses, so a headless run is a Play
        // session and not a second definition of one — the snapshot it takes is what would let a Stop
        // restore the authored scene, and a capture that entered Play by some private shortcut would drift
        // from the editor the day either changed.
        //
        // The camera is PINNED first, and that is the whole reason this block is not one line. Play hands
        // the view to the scene's own CameraComponent (Scene::UpdateActiveCameraSource), which would take
        // the shot away from `--camera`/`--look` in any scene that has a camera entity — and take it
        // SILENTLY, because the placement below asks for an EditorCamera and would simply not find one.
        // Pinning is the engine's existing "this view is driven from outside" mechanism and headless
        // capture is exactly that case, so `--play` changes what MOVES in the frame and nothing about
        // where the frame is taken from.
        if ( auto& shot = ShotOptions::Get();
             shot.PlayActive() && recordedFrame && m_Workspace.ActiveScene() &&
             m_Workspace.ActiveScene()->GetState() == ::Desert::Core::Scene::SceneState::Edit )
        {
            if ( m_Workspace.ActiveScene()->GetActiveCamera() )
            {
                // --shot-player-view: the frame IS the player's view (UE's PIE viewport looks through the
                // player controller's view target), so nothing is pinned and Play picks the view as it would for
                // a person - the pawn's camera once a pawn is possessed.
                if ( !shot.PlayerView )
                    m_Workspace.ActiveScene()->PinActiveCamera( m_Workspace.ActiveScene()->GetActiveCamera() );
                if ( shot.FlightRoute.has_value() )
                {
                    // The frame log's segment opens once the warm-up is over (EndFrame); the recorder sets the
                    // profiler's one-frame window itself for as long as it records.
                    LOG_INFO( "[Flight] '{}': {:.0f} m at {:.0f} cm/s, {} warm-up frame(s) then {} frame(s); "
                              "CSV to '{}'",
                              shot.FlightRoute->Spec, Flight::RouteLength( *shot.FlightRoute ) / 100.0,
                              shot.FlightSpeed, Flight::kWarmupFrames, shot.Frames - Flight::kWarmupFrames,
                              shot.FlightCsv );
                }
                m_Play.Play();
                LOG_INFO( "[Shot] --play: gameplay running at a fixed {} s step; the {} captured frames are "
                          "{} s of simulated time",
                          ShotOptions::PlayStepSeconds, shot.Frames, shot.SimulatedSeconds( shot.Frames ) );
            }
            else
            {
                // Refused rather than played anyway: with nothing to pin, Play would pick a view of its own
                // and the capture would answer a question about a pose nobody asked for — while looking
                // exactly like a legitimate result.
                LOG_ERROR( "[Shot] --play refused: scene '{}' has no active camera to pin, and Play would "
                           "choose the view itself. No gameplay time advanced; this capture is a frozen "
                           "world.",
                           m_Workspace.ActiveScene()->GetSceneName() );
                shot.Play = false;
            }
        }
    }

    void ShotDirector::PlaceCamera( const bool startupLoading )
    {
        // Screenshot mode, FIRST HALF: place the camera for the frame that is about to be rendered.
        //
        // Before the render, and the capture (EndFrame) only after this frame is SUBMITTED: the frame written
        // as frame_N is placed here while m_ShotFrame is N - 1, at Parameter( N - 1 ), rendered, submitted by
        // the present, and only then read back. Both halves matter on a MOVING path - placing after the
        // render, or reading back before the submit (at the update's own end, where the scene image still
        // holds the previous frame), each leaves the written image a frame behind its pose and the final
        // frame short of `--camera-to` / `--look-to`. In this order the final frame lands on it.
        //
        // With `--camera-to` / `--look-to` the pose is re-placed EVERY frame, walking the path across
        // exactly the warm-up frames. Without them `HasMotion()` is false, the placement happens once at
        // parameter 0, and the pose it computes is (Position, Forward) to the bit.
        if ( auto& shot = ShotOptions::Get(); shot.Active() && shot.HasCamera && !m_SceneFiles.HasPendingLoad() &&
                                              !startupLoading &&
                                              ( !m_ShotCameraPlaced || shot.HasMotion() || shot.FlightRoute ) )
        {
            if ( ::Desert::Core::EditorCamera* cam = m_Workspace.ActiveEditorCamera();
                 ( cam != nullptr ) && shot.FlightRoute )
            {
                const Flight::Pose pose =
                     Flight::PoseAt( *shot.FlightRoute, Flight::DistanceAt( m_ShotFrame, shot.FlightSpeed,
                                                                            ShotOptions::PlayStepSeconds ) );
                PlaceEditorCamera( *cam, pose.Position, pose.Forward );
                cam->SetInputEnabled( false );
            }
            else if ( cam != nullptr )
            {
                // THE SAME PLACEMENT THE CONTROL CHANNEL USES. It used to be spelled out here, with the
                // framing distance written twice on one line as a bare 500.0f — and it was the ONLY way to
                // place the camera at all, so a developer who wanted a viewpoint and no capture had to
                // launch with `--shot --shot-frames 1000000` to reach it. See ViewportCameraProperties.hpp.
                const ShotCamera view = shot.CameraAt( shot.Parameter( m_ShotFrame ) );
                PlaceEditorCamera( *cam, view.Position, view.Forward );
                cam->SetInputEnabled( false ); // nothing may nudge it between here and the capture
            }
            m_ShotCameraPlaced = true;
        }
        else if ( shot.Active() && !shot.HasCamera && !shot.FlightRoute && !m_ShotCameraPlaced &&
                  m_Gate.Recording() )
        {
            FrameScene();
            m_ShotCameraPlaced = true;
        }
    }

    void ShotDirector::FrameScene()
    {
        // NO --camera / --look: THE SHOT FRAMES THE SCENE, as F does on a selection (UE FocusViewportOnBox).
        // Taken on the FIRST RECORDED frame and not earlier, because the gate admits that frame only once
        // the scene load, the background cook and the content stream have settled — so every mesh the
        // picture will show is parsed and measured, and the record size (the aspect) is final. The view
        // direction is FIXED, not the camera's own: --look when given, else UE's default perspective view
        // (DefaultPerspectiveViewForward) — the camera's own pointed up and framed from under the ground.
        const auto&                   scene = m_Workspace.ActiveScene();
        ::Desert::Core::EditorCamera* cam   = m_Workspace.ActiveEditorCamera();
        if ( !scene || cam == nullptr )
        {
            LOG_ERROR(
                 "[Shot] no --camera/--look and no active scene view to frame: the camera stays where it is" );
            return;
        }
        if ( cam->GetProjectionType() != ::Desert::Core::ProjectionType::Perspective )
        {
            LOG_ERROR( "[Shot] no --camera/--look: framing the scene needs a perspective viewport, this one is "
                       "orthographic; the camera stays where it is" );
            return;
        }
        const ScenePrimitiveBounds bounds =
             MeasureScenePrimitives( scene->GetRegistry(), &SharedPrimitiveSubmeshes );
        if ( bounds.Missing > 0 )
            LOG_WARN(
                 "[Shot] framing: {} primitive(s) whose asset is not read yet are outside the measured bounds",
                 bounds.Missing );
        if ( Geometry::IsEmpty( bounds.Box ) )
        {
            LOG_ERROR( "[Shot] no --camera/--look and the scene has no measurable primitive (mesh, foliage, "
                       "landscape, effect) to frame: the camera "
                       "stays where it is" );
            return;
        }
        const float aspect =
             static_cast<float>( m_Gate.RecordWidth() ) / static_cast<float>( m_Gate.RecordHeight() );
        const auto&      shot    = ShotOptions::Get();
        const glm::vec3  forward = shot.HasLook ? shot.Forward : DefaultPerspectiveViewForward();
        const FramedView view    = FrameBox( bounds.Box, forward, cam->GetFOV(), aspect );
        cam->SetNear( view.Near );
        cam->SetFar( view.Far );
        PlaceEditorCamera( *cam, view.Position, view.Forward );
        cam->SetInputEnabled( false );
        LOG_INFO( "[Shot] framed {} mesh(es), {} instance(s), {} tile(s), {} effect(s): box ({}, {}, {})..({}, "
                  "{}, {}), camera ({}, {}, {}), near {} far {}",
                  bounds.Meshes, bounds.Instances, bounds.Tiles, bounds.Effects, bounds.Box.Min.x,
                  bounds.Box.Min.y, bounds.Box.Min.z, bounds.Box.Max.x, bounds.Box.Max.y, bounds.Box.Max.z,
                  view.Position.x, view.Position.y, view.Position.z, view.Near, view.Far );
    }

    bool ShotDirector::CountRenderedFrame( const bool recordedFrame, RecordedFrame& frame )
    {
        // Screenshot mode, SECOND HALF: the frame just recorded is the frame that gets written. The frame
        // count is not decoration — a temporally accumulating pass needs several frames to converge, so an
        // early shot is a picture of the dither rather than of the scene.
        // `recordedFrame` CARRIES `!ContentSettling()`, AND THAT IS THE CORRECTNESS OF EVERY CAPTURE THIS
        // REPOSITORY TAKES. `--shot-frames N` counts rendered frames, and before the cloud kinds became
        // demand-driven every one of them was a frame whose content was already resident. Counting from
        // the first frame after a scene load would now start the count while a worker is still reading
        // the sky, so a low-frame capture would photograph a scene with no clouds in it and file it as
        // the picture of the scene -- the same shape as the blank-PNG trap the verification skill warns
        // about, and just as invisible in a diff of two such frames.
        // COUNTED WHEN THE TICK RECORDS THE FRAME, NOT WHEN IT IS ANNOUNCED (D1): with pipelining a frame is
        // announced after the next tick, so a count taken there named frame K's log lines with frame K-1's image.
        const auto& shot = ShotOptions::Get();
        if ( !shot.Active() || !recordedFrame || m_ShotFrame >= shot.Frames )
            return false;
        ++m_ShotFrame;

        // The sequence counts RENDERED frames, so `frame_00001` is the first frame rendered, from path
        // parameter 0, and `frame_000NN` at --shot-frames NN is the last, from parameter 1. When
        // `--shot-every` divides `--shot-frames` the last file of the sequence and the `--shot` PNG are
        // the same image — a cheap invariant to check a capture against.
        if ( !shot.Sequence.empty() && ( m_ShotFrame % shot.SequenceEvery ) == 0 )
            frame.SequenceIndex = m_ShotFrame;
        frame.LastFrame = m_ShotFrame >= shot.Frames;
        return true;
    }

    bool ShotDirector::WantsPixels( const RecordedFrame& frame )
    {
        return frame.Recorded &&
               ( frame.SequenceIndex >= 0 || ( frame.LastFrame && !ShotOptions::Get().Output.empty() ) );
    }

    bool ShotDirector::WantsSceneColor( const RecordedFrame& frame )
    {
        return frame.Recorded && frame.LastFrame && !ShotOptions::Get().HdrOutput.empty();
    }

    int32_t ShotDirector::Finish() const
    {
        // WHAT THE CAPTURE COST ON THE DEVICE, AT THE ONE INSTANT THE PICTURE DESCRIBES.
        //
        // Until this line the only memory readings a headless run produced came from BOOT and
        // from the moment a renderer slot was built — both of them BEFORE any texture the scene
        // needs has been uploaded, because `TextureService::Get` builds the GPU texture on first
        // use and first use is a frame. Measured on the world scene: at "Renderer slot 0 built"
        // the ledger reports AssetService holding 76 shaders and ZERO Image2D, and the scene's
        // one texture only appears a hundred frames later. So every figure anybody had for
        // "texture memory on this scene" was taken before the textures existed.
        //
        // Unconditional, and not behind `--gpu-profile`: a reading nobody remembers to ask for
        // is a reading nobody has. It is three queries and one locked walk, once, on the frame
        // that ends the process.
        LOG_INFO( "[Memory] shot taken — {}", Graphic::MemoryReadout::Take().Report() );
        LOG_INFO( "[Resources] {}", Graphic::ResourceLedger::Report() );
        LOG_INFO( "[Memory] {}", Graphic::MemoryWatch::Report() );
        // A capture that wrote no PNG must not leave a zero exit status behind: the whole value of
        // an exit code is that a script can trust it, and this one used to say "fine" either way.
        return m_ShotFailed ? 1 : 0;
    }
    void ShotDirector::FrameRecorded( const bool recordedFrame, const bool startupLoading,
                                      const bool contentSettling, const uint64_t gameFrame )
    {
        RecordedFrame frame{ .Recorded        = recordedFrame,
                             .StartupLoading  = startupLoading,
                             .ContentSettling = contentSettling,
                             .GameFrame       = gameFrame };
        // A frame after the capture's last one is no frame of it (pipelining records one more before the last
        // is announced and the capture closes).
        frame.Recorded = CountRenderedFrame( recordedFrame, frame );
        if ( frame.SequenceIndex >= 0 )
            LOG_INFO( "[Shot] recorded frame_{:05d} (game frame {})", frame.SequenceIndex, frame.GameFrame );
        m_PendingFrame = std::move( frame );
    }

    std::optional<ShotDirector::RecordedFrame> ShotDirector::TakePendingFrame()
    {
        std::optional<RecordedFrame> taken = m_PendingFrame;
        m_PendingFrame.reset();
        return taken;
    }

    // The profiler window is no longer read here: the --flight rows are the play session's frame log.
    std::optional<int32_t> ShotDirector::EndFrame( ProfilerWindow& /*profiler*/,
                                                   const std::optional<RecordedFrame>& pending )
    {
        // AFTER THE SUBMIT, FROM THE FRAME'S OWN COPY. The update only RECORDS this frame's commands; they reach
        // the queue in PresentFinalImage, and the copy of its final image is recorded among them (the layer's
        // CaptureFramePresented). A live readback here read whatever the image held at the announcement: frame
        // K-1's (a readback in the update, measured 10-27) or, pipelined, frame K+1's - never reliably K's (D1/D3,
        // NET-PAWN-TELEPORT-FRAME). The record is THE PRESENTED FRAME'S, taken by value when that frame ended
        // (OVERLAP-ON-3), counted when its tick recorded it.
        if ( !pending )
            return std::nullopt;
        const RecordedFrame frame = *pending;

        const auto& shot = ShotOptions::Get();
        // --flight: the session's frame log records the route from the first frame past the warm-up (pipelines
        // compiling and the start neighbourhood settling are not a statement about streaming), the CSV with it.
        if ( shot.FlightRoute && !m_Play.FrameLog().Recording() && m_ShotFrame >= Flight::kWarmupFrames &&
             m_Workspace.ActiveScene() && !m_SceneFiles.HasPendingLoad() && !frame.StartupLoading &&
             m_Workspace.ActiveScene()->GetState() == ::Desert::Core::Scene::SceneState::Play )
            if ( const auto begun =
                      m_Play.FrameLog().Begin( std::string( FrameLogRecorder::kFlightSegment ), shot.FlightCsv );
                 !begun )
            {
                LOG_ERROR( "[Flight] {}", begun.GetError() );
                MarkFailed();
            }
        if ( !frame.Recorded )
            return std::nullopt;

        // THE FRAME'S OWN PIXELS (UE FScreenshotRequest): copied in this frame's submission, so what a later
        // frame has rendered since cannot be filed under this frame's name. Only THAT frame's fence is waited
        // (UE FRHIGPUTextureReadback), never the device: the frame in flight behind it keeps running, so a
        // dense sequence stays pipelined. A failed wait is logged here; the writers below refuse the copy.
        for ( const FrameCopy* copy : { &frame.Pixels, &frame.SceneColor } )
            if ( copy->Readback )
                if ( const Common::BoolResultStr waited = copy->Readback->Wait(); !waited )
                    LOG_ERROR( "[Shot] game frame {}: its own copy cannot complete: {}", frame.GameFrame,
                               waited.GetError() );
        if ( frame.SequenceIndex >= 0 )
        {
            char name[64];
            std::snprintf( name, sizeof( name ), "/frame_%05d.png", frame.SequenceIndex );
            const std::string path = shot.Sequence + name;
            if ( !m_Capture.WriteShotPng( path, frame ) )
            {
                LOG_ERROR( "[Shot] sequence frame {} not written to '{}'", frame.SequenceIndex, path );
                m_ShotFailed = true;
            }
        }
        if ( !frame.LastFrame )
            return std::nullopt;
        if ( !shot.Output.empty() && !m_Capture.WriteShotPng( shot.Output, frame ) )
        {
            LOG_ERROR( "[Shot] the final frame was not captured to '{}'", shot.Output );
            m_ShotFailed = true;
        }
        if ( !shot.HdrOutput.empty() && !m_Capture.WriteSceneColorPfm( shot.HdrOutput, frame ) )
        {
            LOG_ERROR( "[Shot] the final frame's HDR scene colour was not written to '{}'", shot.HdrOutput );
            m_ShotFailed = true;
        }
        if ( shot.GpuProfile )
            ProfilerWindow::DumpProfilerToLog( m_Workspace.PrimaryRenderer(), m_Workspace.ActiveScene().get() );
        if ( shot.FlightRoute )
        {
            const auto ended = m_Play.FrameLog().End( FrameLogRecorder::kFlightSegment );
            if ( !ended )
                LOG_ERROR( "[Flight] {}", ended.GetError() );
            const auto summary = m_Play.FrameLog().Summary( FrameLogRecorder::kFlightSegment );
            if ( !summary )
                LOG_ERROR( "[Flight] {}", summary.GetError() );
            if ( !ended || !summary )
                MarkFailed();
        }
        return Finish();
    }
} // namespace Desert::Editor
