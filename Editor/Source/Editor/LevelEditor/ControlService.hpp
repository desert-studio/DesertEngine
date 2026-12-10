#pragma once

// THE CONTROL CHANNEL (UE: Remote Control / Automation Driver — a service beside the editor, not the editor).
//
// The socket a client (DesertCtl, the MCP server) drives the editor through: accept, read one request, run
// it against the live editor, and release its reply only after a frame that already reflects it
// (Editor/Core/Control/ControlPipeline.hpp has the argument). A member of EditorLayer BY VALUE, declared after
// every module it reads; it asks them through their own verbs (HasPendingRequests, HasPendingLoad...) and never
// through their fields, and it knows nothing of EditorLayer — what only the layer knows (is the start-up still
// loading, close the application) crosses as an argument or a return value.
//
// The order around one frame is:
//   OnUpdate      ServiceChannel()            read a request, run it, arm the gate
//   OnUpdate      ...deferred queues drain, the scene renders...
//   OnUpdate      SampleFrameQuiescence()     what was still outstanding while this frame was made
//   OnUIRender    RecordWindowCaptureIfDue()  the interface's draw is enqueued, then (when due) the copy behind it
//   render task                               interface graph (acquires the back buffer), copy, submit, present
//   OnFramePresented                          judge the frame; take the shot; release the reply

#include "Editor/Core/CommandPalette.hpp"
#include "Editor/Core/Control/ControlPipeline.hpp"
#include "Editor/Core/Control/ControlProtocol.hpp"
#include "Editor/Core/Control/ControlSocket.hpp"
#include "Editor/Core/Control/ControlState.hpp"
#include "Editor/LevelEditor/ViewportCameraDrive.hpp"
#include "Editor/LevelEditor/ViewportCapture.hpp"
#include "Editor/Core/Selection/SelectionTransformProperties.hpp"



#include <Common/Core/FrameBurst.hpp>
#include <Engine/Graphic/Neural/FusedMlpCompute.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Desert::Core
{
    class EditorCamera;
    class Scene;
}

namespace Desert::Runtime
{
    class TextureService;
}

namespace Desert::Editor
{
    class CommandRegistry;
    class DocumentHost;
    class PanelRegistry;
    class PlaySession;
    class SceneFiles;
    class SceneWorkspace;
    class ViewportCapture;

    class ControlService
    {
    public:
        ControlService( SceneWorkspace& workspace, SceneFiles& sceneFiles, PlaySession& play,
                        DocumentHost& documents, ViewportCapture& capture, PanelRegistry& panels,
                        const CommandRegistry& commands )
             : m_Workspace( workspace ), m_SceneFiles( sceneFiles ), m_Play( play ), m_Documents( documents ),
               m_Capture( capture ), m_Panels( panels ), m_Commands( commands )
        {
        }

        // Present only when `--control-socket` named one; silent otherwise. See
        // Editor/Core/Control/ControlChannelOptions.hpp for why an editor does not listen by default.
        [[nodiscard]] Common::BoolResultStr Listen( const std::string& socketPath )
        {
            return m_ControlSocket.Listen( socketPath );
        }

        // THE GAME CLOCK OF A PLAY THE CHANNEL DRIVES (UE: an automation test ticks PIE at a fixed step, and a
        // paused PIE moves only by Advance Single Frame). While this editor listens and Play runs, the world
        // moves ONLY inside an `advance` (one fixed step of ShotOptions::PlayStepSeconds per frame until the
        // mark) and inside a frame burst (one such step on each pose's first frame, the frame its camera drive
        // steps on: Common::FrameBurst); zero on every other frame. On the wall clock a scenario's world kept
        // walking through every frame a key, a shot or a census waited for -- a 0.5 s `advance` with W held
        // carried the pawn 11 m (GP1 p3), and no two runs agreed. A frame burst OUTSIDE Play takes the fixed step
        // too, on every frame of the burst, warm-up included: the world's clock is then the preview clock, but the
        // frame's step drives what integrates time above it (the auto exposure), so a replay's exposure path is a
        // function of its frames (GRASS-FLICKER-RESIDUE D5). Empty when not listening, or outside Play with no
        // burst running: the caller keeps its own step.
        [[nodiscard]] std::optional<float> DrivenFrameSeconds() const;

        // THE PREVIEW CLOCK AND THE CAMERA DRIVE OF AN EDITED WORLD THE CHANNEL DRIVES, ONE RULE FOR BOTH, the same
        // rule outside Play: while this editor listens and no Play runs, preview time (UpdateAnimationInEditor,
        // particles, wind) and the camera drive (Camera.Spin / Glide / Tilt, ViewportCameraDrive) move ONLY inside
        // a `frames N` wait, one fixed step of ShotOptions::PlayStepSeconds and one drive step per counted frame,
        // and hold on every other frame; inside a frame burst (Common::FrameBurst) once per pose, never in its
        // warm-up. On the wall clock every step of a scenario cost the runner's poll (a second) of preview time,
        // so `10 frames render` after a parameter change showed a blend space 2-3 s on, past its 1.5 s axis
        // smoothing (ANIM-BS2D-RUNTIME fix 4); a camera that stepped on idle frames gave two plays of one pan
        // different frames (GRASS-T0 D1). True on an advancing frame, false on any other; empty when not
        // listening or in Play (the caller keeps the preferences' Realtime and the measured step).
        [[nodiscard]] std::optional<bool> DrivenPreviewCounting() const;

        // UNDER THE MEASURE (`measure on`), a frame outside `frames N` of a settled editor is not built: the layer
        // skips TickWorlds and the viewport keeps the last counted frame. False outside the measure and in Play,
        // and false while any entry the last built frame decides is raised (kDecidedByTheFrame in the .cpp): only
        // a built frame can lower it, so such a frame is always followed by one.
        [[nodiscard]] bool MeasureHoldsFrame() const;
        // View 0 must make its linear capture (SceneRenderer::RequestLinearCapture) this frame: under the measure,
        // or while a `shot.viewport` with `hdr` is in flight.
        [[nodiscard]] bool WantsLinearCapture() const;

        // Drained at the TOP of OnUpdate: accept, read one request, execute it. Everything it can run is
        // a palette entry.
        void ServiceChannel();
        // Sampled after the deferred queues have drained and BEFORE the scene is rendered — "was anything
        // outstanding while this frame was being made". Judged later, by the gate, at OnFramePresented.
        // Also called once at the end of OnAttach: an unsampled census must not read as a settled editor.
        // It never writes the entries the frame decides (Displacement, SubsurfaceHistory, MaterialPipelines,
        // GrassInstances): their one writer is OnFramePresented, and the fresh census carries them over unchanged.
        // @p startupLoading is the layer's start-up staging or content settle, still running.
        // @p hlodBuild: a Build HLODs started by a command - still baking, its progress and its outcome
        // (WorldPartitionPanel::TickBuild).
        // @p liveCoding: a Live Coding patch scanning, compiling, linking or waiting for the frame boundary, and
        // the last patch's outcome (LiveCoding::LiveCodingSession::Report).
        // @p meshDropsLoading: a viewport's AsyncMeshLoader still imports or has not spawned a dropped mesh.
        // @p modelingPreviewOutstanding: the active viewport's modeling tool preview has not landed
        // (ViewportPanel::ModelingPreviewOutstanding).
        void SampleFrameQuiescence( bool startupLoading, bool reflectionCapturesFilling, bool texturesStreaming,
                                    const Control::BackgroundReport& hlodBuild,
                                    const Control::BackgroundReport& liveCoding, bool miniMapBuildRunning,
                                    bool meshDropsLoading, bool editorHLODsReading,
                                    bool modelingPreviewOutstanding );
        // CAPTURING THE COMPOSITED FRAME, in two halves, because a swapchain image may only be touched
        // between its acquire and its present.
        //
        // Recorded at the end of OnUIRender, while the frame is still being built and the image is
        // legitimately ours; collected in OnFramePresented, once the present that carried the copy has
        // gone out. Doing it all after the present produced a correct picture and a Vulkan spec violation
        // that only the validation layer mentioned — see the definition.
        void RecordWindowCaptureIfDue();
        // A window shot (`shot.window`) is in flight: every frame until it is taken renders the SDR rendition of
        // an HDR output (Graphic::SetSdrCaptureRendition, HDR-OUTPUT p3), so the captured frame is one of them.
        [[nodiscard]] bool WindowShotPending() const;
        // THE FRAME A PRESENTED NOTIFICATION JUDGES (OVERLAP-ON-3): the serial of the update that BUILT it and the
        // quiescence sampled while it was built, taken by value when the frame ends (EditorLayer::
        // CaptureFramePresented). A frame presented on the render task is announced after the NEXT update has
        // served the channel and sampled its own census, so neither is read at the announcement.
        // ViewportCopy: THIS frame's final image, copied in its own submission while a `shot.viewport` waits for
        // its effect (UE FScreenshotRequest: the picture is the judged frame's, never the live image the next
        // frame is already drawing into). Recorded by the layer (EditorLayer::CaptureFramePresented); null when
        // no viewport shot was held at the frame's end.
        struct BuiltFrame
        {
            uint64_t                                       Serial = 0;
            Control::EditorQuiescence                      Quiescence;
            std::shared_ptr<const ShotDirector::FrameCopy> ViewportCopy;
        };
        [[nodiscard]] BuiltFrame CaptureBuiltFrame() const
        {
            return BuiltFrame{ m_FrameIndex, m_FrameQuiescence, nullptr };
        }
        // A `shot.viewport` waits for its effect, or the frame ending now ends a pose of a frame burst: the frame
        // copies its final image for it.
        [[nodiscard]] bool ViewportShotPending() const
        {
            return ( m_ControlInFlight && m_ControlInFlight->Operation == Control::Op::ShotViewport &&
                     m_ControlGate.Holding() == Control::GateSubject::Effect ) ||
                   BurstWritesFrame( m_FrameIndex );
        }
        // The frame is out: judge it, take a `shot.*`, release the reply. Returns the exit status of a `quit`
        // whose reply has gone out — the layer closes the application with it.
        // @p displacementUnsettled: the presented frame drew a displaced primitive's base while its twin was on
        // its way (DisplacementStats::Unsettled, read after the frame's EndFrame).
        // @p materialPipelinesCompiling: the presented frame drew a default-surface stand-in for a material
        // whose own pipeline was on a worker (SceneWorkspace::MaterialPipelinesCompiling).
        // @p grassInstancesSettling: the presented frame drew grass whose instance buffers may be truncated
        // (SceneWorkspace::GrassInstancesSettling).
        // These four are the frame's own verdict and this is their only writer: they stay in the live census
        // until the next frame is announced (SampleFrameQuiescence carries them, MeasureHoldsFrame reads them).
        // @p built: the presented frame (CaptureBuiltFrame at its end). The gate judges its serial and the
        // quiescence sampled while it was built, never the serial or the census of the frame being built now.
        [[nodiscard]] std::optional<int32_t> OnFramePresented( const BuiltFrame& built,
                                                               bool              displacementUnsettled,
                                                               bool              subsurfaceHistoryConverging,
                                                               bool              materialPipelinesCompiling,
                                                               bool              grassInstancesSettling );

        // OnDetach: drain a window PNG still being written (its ticket back to the swap chain), abandon a request
        // still in flight (logged, never answered) and remove the socket file.
        void Close();

    private:
        // Executes one request and decides whether its reply leaves now or waits for the frame that proves
        // it. THE ONLY place a control request is run: there are two ways to arrive at one — read off the
        // socket, or released by the readiness gate several frames later — and one way to run it.
        void RunControlRequest( const Control::Request& request );
        // Drop an in-flight request whose CONNECTION has gone, rather than answering its successor. True
        // when it did. See the definition: a reply of 311 commands was measured reaching the wrong client.
        [[nodiscard]] bool AbandonControlRequestIfItsAskerIsGone();
        // Runs one request against the live editor. Never throws, always answers.
        [[nodiscard]] Control::Response ExecuteControlRequest( const Control::Request& request );
        // nn-check: the NN layer's fused MLP on the GPU against its CPU reference (see the definition).
        // nn-check: records every path's run into this frame's graph and holds the reply (nullopt) until that
        // frame completes on the GPU. A path the device cannot run, or whose kernels are refused (the shader's
        // compile/reflect reason from ShaderService::AcquireVariant), is reported refused WITH that reason beside
        // the paths that ran; only a missing NN layer is a reply returned now.
        [[nodiscard]] std::optional<Control::Response> SubmitNnCheck( int64_t id );
        // Top of ServiceChannel: sends the held nn-check reply once its frame completed. True while one is held
        // (the channel reads nothing else meanwhile, so the ordering guarantee holds).
        bool                            ServiceNnCheck();
        // Top of ServiceChannel: sends a window shot's held reply once its worker has written the PNG. True while
        // one is held (the channel reads nothing else meanwhile, like ServiceNnCheck).
        bool                            ServiceShotWrite();
        [[nodiscard]] Control::Response CompleteNnCheck();
        // ServiceChannel's half that reads and runs this frame's request.
        void ServiceRequest();
        // A placed pose of the editor camera is a camera cut of every view @p camera feeds (see the definition).
        void CutViewsOf( const ::Desert::Core::EditorCamera& camera );
        // A frame burst starts: every view of the active scene is cut, in the editor and in Play alike.
        void CutBurstViews();
        // A frame burst's warm-up ends: every view of the active scene settles its exposure.
        void SettleBurstExposure();
        // THE FRAME BURST'S HALVES. The burst frame (counted from 0 after the cut) the frame with @p serial is;
        // empty outside the running burst.
        [[nodiscard]] std::optional<uint32_t> BurstFrameOf( uint64_t serial ) const;
        // The frame with @p serial ends a pose of the running burst: its image is written.
        [[nodiscard]] bool BurstWritesFrame( uint64_t serial ) const;
        // OnFramePresented: writes the pose's image when @p built ends one (its own ViewportCopy).
        void WriteBurstImage( const BuiltFrame& built );
        // The burst's reply, from the gate's @p reply: its images, or the first that could not be written. Ends
        // the burst.
        [[nodiscard]] Control::Response FinishBurst( const Control::Response& reply );
        // `measure on|off` (see the definition).
        [[nodiscard]] Control::Response SetMeasure( const Control::Request& request );
        // `shot.viewport --hdr`: writes the linear PFM beside the PNG; false with the reason logged.
        bool WriteViewportPfmBeside( const std::string& pngPath );
        // The palette's dictionary, built from the CommandRegistry the palette reads (one list, two readers).
        [[nodiscard]] std::vector<PaletteCommand> BuildDictionary() const;
        // The `set` for the channel's second subject — the editor's own view. See
        // Editor/Core/ViewportCameraProperties.hpp for why a camera pose is a property write and not a
        // palette command.
        [[nodiscard]] Control::Response SetViewportCameraProperty( const Control::Request& request );
        // `selection set SunElevation|SunAzimuth <deg>` on a directional light (PORT-SUN-ROTATION).
        Control::Response SetSelectedSunAngle( const Control::Request& request, Common::UUID uuid,
                                               const Core::SelectionTransform& before );
        // The `selection` subject's entity and its transform: exactly one selected entity that has a
        // TransformComponent, or a refusal saying what is selected instead.
        [[nodiscard]] Common::ResultStr<std::pair<Common::UUID, Core::SelectionTransform>>
        SelectedTransform() const;
        // The refusal of a command that addresses the active view's camera (the viewport's pose, lens, glide,
        // spin, tilt) when that camera is not one it can drive; a frame burst addresses the scene's views and
        // never refuses with it.
        [[nodiscard]] std::string NoEditorCameraReason() const;
        // Everything ControlState needs, read off the editor's modules in one pass.
        [[nodiscard]] Control::EditorSnapshot TakeEditorSnapshot() const;

        SceneWorkspace&        m_Workspace;
        SceneFiles&            m_SceneFiles;
        PlaySession&           m_Play;
        DocumentHost&          m_Documents;
        ViewportCapture&       m_Capture;
        PanelRegistry&         m_Panels;
        const CommandRegistry& m_Commands;

        Control::ControlSocket m_ControlSocket;

        // The gate that makes "command -> frame -> snapshot" a property rather than a coincidence. Armed
        // when a request executes; discharged by the first PRESENTED frame that was rendered with nothing
        // outstanding. Editor/Core/Control/ControlPipeline.hpp has the argument.
        Control::FrameGate m_ControlGate;

        // The request whose reply the gate is holding, and the reply itself. Held together because they
        // are one thing: a reply parked without its request could not say what it was answering, and a
        // request parked without its reply would have to be re-run to produce one.
        std::optional<Control::Request>  m_ControlInFlight;
        // Camera.Spin / Glide / Tilt, stepped in ServiceChannel on an advancing frame (DrivenPreviewCounting).
        ViewportCameraDrive m_CameraDrive;
        std::optional<Control::Response> m_ControlPendingReply;

        struct PendingNnCheck
        {
            int64_t                                                        Id = 0;
            std::string                                                    Forced;
            std::vector<std::unique_ptr<Engine::Neural::FusedMlpCheckRun>> Runs;
            /// A path that did not run. DeviceLacksIt: the resolver refused it because the device does not
            /// expose what it needs - an expected answer. Otherwise the device claims the path and the kernel,
            /// its pipeline or its readback refused - a defect, and the check fails on it.
            struct Refusal
            {
                std::string Path;
                std::string Reason;
                bool        DeviceLacksIt = false;
            };
            std::vector<Refusal> Refused;
        };
        /// DeviceSnapshot::NnLastCheck: the last completed nn-check's (path, verdict), every asked path once.
        std::vector<std::pair<std::string, std::string>> m_NnLastCheck;
        std::unique_ptr<Engine::Neural::FusedMlpCompute> m_NnCompute; ///< the NN pipelines, kept across checks
        std::optional<PendingNnCheck>                    m_NnCheck;

        // A window shot whose PNG a worker is writing (ViewportCapture::BeginWindowPng); its reply goes out from
        // ServiceShotWrite to the client that asked, once the file is on disk.
        struct PendingShotWrite
        {
            int64_t                         Id             = 0;
            uint64_t                        Client         = 0;
            double                          PixelsPerPoint = 1.0;
            ViewportCapture::WindowPngWrite Write;
        };
        std::optional<PendingShotWrite> m_ShotWrite;
        // @p request has run on this frame: its @p reply (a shot: its capture) waits for a frame that shows it.
        void HoldForEffect( const Control::Request& request, Control::Response reply )
        {
            m_ControlInFlight       = request;
            m_ControlPendingReply   = std::move( reply );
            m_ControlInFlightClient = m_ControlSocket.ClientGeneration();
            m_ControlGate.ArmAfterExecution( m_FrameIndex, Control::FrameGate::Clock::now() );
        }
        // The last present's time: a frame over kLongFrameMs since it is named in editor.log ([Control] long
        // frame).
        std::optional<std::chrono::steady_clock::time_point> m_LastPresent;
        // WQH p3: the profiler publication a long frame fell in; once that window is published, its hitches (the
        // frames' largest self scopes, any thread) are logged under the long frame, so it is named, not guessed.
        std::optional<uint64_t> m_LongFrameWindow;
        void                    LogLongFrameWindowIfPublished();

        // WHICH CONNECTION asked for it. Not "was somebody connected": the editor notices a disconnect and
        // accepts the next client in the SAME service call, so a request parked across that gap would have
        // its reply written to a stranger. Measured — a 311-command answer delivered to the wrong client,
        // with an id that matched because both had sent 1.
        uint64_t m_ControlInFlightClient = 0;

        // The outstanding work sampled while THIS frame was being built. Not read at the moment the gate
        // judges it: by then the answer has moved on, and the question is about the picture. Two writers, one per
        // entry: SampleFrameQuiescence the entries known before the frame, OnFramePresented the four the last
        // built frame decides (kDecidedByTheFrame), which the sampler carries over and never writes.
        Control::EditorQuiescence m_FrameQuiescence;

        // Frames presented since the layer attached. The gate's clock — deliberately the channel's own count
        // and not the renderer's frame-in-flight index, which wraps at three and could not order anything.
        uint64_t m_FrameIndex = 0;
        // ServiceChannel has begun a frame: the next one advances m_FrameIndex.
        bool m_FrameBuildBegun = false;
        // The command registry's group index has been learnt from one full Build (ServiceChannel, WQH p2).
        bool m_CommandIndexLearnt = false;

        // A `quit` the channel asked for. Honoured after its reply has actually gone out, so the last
        // answer is not lost to the exit — a client that never hears "ok" cannot tell a clean shutdown
        // from a crash.
        std::optional<int32_t> m_ControlQuitCode;

        // An `advance`'s mark on Play's simulated clock (PhysicsWorld::GetSimulatedSeconds): the reply is held
        // (PendingWork::GameTime) until the clock reaches it, or Play ends.
        std::optional<double> m_AdvanceUntil;

        // A `frames`'s mark on m_FrameIndex: the id of the frame after the last one it waits for. The reply is
        // held (PendingWork::FrameCount) while the frame being built is before the last one.
        std::optional<uint64_t> m_FramesUntil;

        // A FRAME BURST'S DETERMINISTIC STREAMING (RAII; UE Movie Render Queue blocks the texture streamer on
        // every frame it renders): constructed on the burst's cut frame, it turns Runtime::TextureService's
        // blocking streaming on, so every frame of the burst, warm-up included, samples the mips the fit granted
        // to the frames played and never the ones the wall clock happened to deliver; its destruction turns it
        // off. Counted holders (MEM-BUDGET2 D2): a burst and `measure on` each hold one, the first holder turns
        // blocking on and the last one released turns it off, so ending a burst inside a measured stretch does not
        // let the streamer go under the measure. Every path that ends m_Burst or m_MeasureStreaming destroys its
        // block, so no path leaves the streamer blocked. Move-only, and not assignable.
        class StreamingBlock
        {
        public:
            StreamingBlock( Runtime::TextureService& textures, uint32_t& holders );
            StreamingBlock( StreamingBlock&& other ) noexcept;
            StreamingBlock( const StreamingBlock& )            = delete;
            StreamingBlock& operator=( const StreamingBlock& ) = delete;
            StreamingBlock& operator=( StreamingBlock&& )      = delete;
            ~StreamingBlock();

        private:
            Runtime::TextureService* m_Textures = nullptr; // null once moved from
            uint32_t*                m_Holders  = nullptr; // ControlService::m_StreamingHolders
        };
        // The holders of the texture streamer's blocking (StreamingBlock); declared before both holders, so it
        // outlives them.
        uint32_t m_StreamingHolders = 0;

        // A `frames` request with a series (Common::FrameBurst) in flight: the burst, the serial of its first
        // frame (the frame its request ran on, after the cut), Play's simulated seconds at that frame (empty
        // outside a Play: the preview clock steps then), the scene whose views were cut (a series is the views of
        // one scene: entering or leaving Play mid-series refuses it), the texture streamer held blocking for the
        // burst's length, the images written and the first write that failed.
        struct RunningBurst
        {
            Common::FrameBurst                   Burst;
            uint64_t                             FirstSerial = 0;
            std::optional<double>                PlayClockAtStart;
            std::weak_ptr<::Desert::Core::Scene> CutScene;
            StreamingBlock                       Streaming;
            uint32_t                             Written = 0;
            std::string                          Error;
        };
        std::optional<RunningBurst> m_Burst;
        // `measure on` to `measure off`: the streamer settles every move before a frame is drawn, so the textures
        // ReleaseWorldResources dropped are back, whole, before a counted frame or a dump reads them (MEM-BUDGET2 D2).
        std::optional<StreamingBlock> m_MeasureStreaming;
        // MEM-BUDGET2 D1: the `frames` step's last counted frame was built on the last update; the next update's
        // ServiceChannel closes the memory window first, before any request can read it.
        bool m_MemoryWindowClosing = false;

        // Decided in ServiceChannel after this frame's request. m_FrameCounted: this frame is inside `frames N` (a
        // burst's frames included). m_FrameAdvances: the preview clock and the camera drive step on it (a counted
        // frame; inside a burst only a pose's first). An uncounted frame is built unless MeasureHoldsFrame holds
        // it, which it never does on an unsettled census.
        bool m_FrameCounted  = false;
        bool m_FrameAdvances = false;

        // `measure on` (SetMeasure).
        // m_MeasureSettling: uncounted frames render because the editor is not settled (logged once per stretch).
        // m_MeasureGpuBefore: GpuEnabled / GpuPassScopes as they were, restored by `measure off`.
        bool                  m_Measure          = false;
        bool                  m_MeasureSettling  = false;
        uint32_t              m_MeasureSettlingFrames = 0; ///< uncounted frames rendered in this settling stretch
        std::pair<bool, bool> m_MeasureGpuBefore = { false, false };

        // The playing scene's simulated seconds; empty outside Play or without a physics world.
        [[nodiscard]] std::optional<double> PlaySimulatedSeconds() const;
        // Play is held behind the world-streaming loading overlay (WorldStreamingWait blocks).
        [[nodiscard]] bool PlayWaitsBehindOverlay() const;
    };
} // namespace Desert::Editor
