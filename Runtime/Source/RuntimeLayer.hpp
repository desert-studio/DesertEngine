#pragma once

#include "QualityMenu.hpp"
#include "MovieRender.hpp"

#include <Engine/UI/Ecs/RegistryUICanvasResources.hpp>
#include <Engine/Core/PlayerStart.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Engine/Assets/ContentGate.hpp>
#include <Engine/Assets/ContentWork.hpp>
#include <Engine/Core/BootSequence.hpp>
#include <Engine/Core/LoadingMovie.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Core/WorldStreamer.hpp>
#include <Engine/Core/Application.hpp>
#include <Engine/Core/Input.hpp>
#include <Engine/Graphic/Framebuffer.hpp>
#include <Engine/Graphic/RenderPass.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Animation/AnimationLibrary.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Input/InputKey.hpp>
#include <UI/UICanvasContext.hpp>
#include <Engine/UI/Ecs/UICanvasRendererEcs.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenComposer.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenPainter.hpp>
#include <Projects/LoadingScreenSettings.hpp>
#if DESERT_DEV_INSTRUMENTS
#include "RuntimeTravelRequest.hpp"
#endif

#include <Common/Core/Entt.hpp>
#include <Common/Core/JobSystem.hpp>

#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <Engine/Graphic/Materials/MaterialExecutor.hpp>

namespace Desert::Graphic
{
    class SceneRenderer;
} // namespace Desert::Graphic

namespace Desert::Graphic
{
    class Framebuffer;
    class RenderPass;
    class GraphicsPipeline;
    class MaterialExecutor;
} // namespace Desert::Graphic
namespace Desert::Audio
{
    class SoundClassRegistry;
} // namespace Desert::Audio
namespace Desert::Graphic::Render2D
{
    class DrawList2D;
    class Render2D;
    class UIRenderTextureCache;
}

namespace Desert::Assets
{
    class ShaderBoot;
} // namespace Desert::Assets
namespace Desert::Core
{
    class BootCover;
    class LoadingPresenter;
    struct LoadableScene;
} // namespace Desert::Core

namespace Desert::Player
{
    // Milliseconds since a startup-clock instant (RuntimeLayer.cpp, RuntimeLayerShots.cpp).
    [[nodiscard]] inline double MsSince( const Core::StartupClock::time_point start )
    {
        return std::chrono::duration<double, std::milli>( Core::StartupClock::now() - start ).count();
    }

    // THE ASSET REGISTRY'S READ, as its worker finished it: the handles bound and the read's own wall time.
    struct RegistryRead
    {
        std::size_t Handles  = 0;
        double      ReadMs   = 0.0;
        double      DoneAtMs = 0.0; // milliseconds from the process start
    };

    /// THE ASSET REGISTRY, READ ON A WORKER FROM THE PROCESS START (UE: the AssetRegistry loads during PreInit
    /// while the RHI is created). Main.cpp starts it once the project and its mounts exist, before the
    /// application, so the read runs beside the window, the instance and the device; the layer's attach waits for
    /// it, loads the sound classes and only then opens the startup movie, whose sound names a class the mix must
    /// already hold. A packaged game reads the registry its packager cooked; a loose run (a development checkout)
    /// gathers one like the editor.
    [[nodiscard]] std::future<Common::ResultStr<RegistryRead>>
    StartRegistryRead( Core::StartupClock::time_point processStart );

    // THE START OF THE PROCESS, owned by the application (RuntimeApp) and read by the layer: the progress the
    // application's constructor and the layer's boot steps report into, and the history that weighs it.
    struct RuntimeStartup
    {
        std::unique_ptr<Core::StartupProgress> Progress;
        Core::StartupClock::time_point         ProcessStart{};
        std::filesystem::path                  HistoryFile; // GameUserDirectory(<project>)/StartupHistory.json
        Core::StartupHistory                   History;     // as read at the start; this start is appended to it
        std::future<Common::ResultStr<RegistryRead>> Registry; // StartRegistryRead's, waited for by the attach
    };

    // The PLAYER layer: loads the opened project's scene, flips it straight into Play (scripts, physics,
    // gameplay camera all live) and blits the rendered frame fullscreen into the swapchain pass, drawing
    // the game's UI over it with the engine's own Render2D batcher. No panels, no gizmos, no editing —
    // the game, exactly as Play-in-editor runs it.
    // (namespace Player: Desert::Runtime already belongs to the engine's runtime services.)
    class RuntimeLayer : public Common::Layer
    {
    public:
        // scenePathOverride: from `--scene <path>`; empty -> the project's DefaultScene.
        // application: the owner, so a UI "quit" button can ask for an ordered close instead of calling
        // std::exit() from inside the frame (which destroys the job system's mutexes under its own live
        // worker threads — see the quit handler in OnUpdate).
        // @p play: how the FIRST level begins Play (`--player-start`); a level switch begins with the default
        // start, since a tag names a start in the level it was given for.
        // @p movie: the --render-movie request; a development build's only (MovieRender.hpp).
        // @p travel: the measured travel (`--travel`, RuntimeTravelRequest.hpp); a development build's only.
        // @p soundClasses: the project's sound class set, owned by the application; the attach loads it.
#if DESERT_DEV_INSTRUMENTS
        RuntimeLayer( std::string scenePathOverride, Core::PlayRequest play,
                      std::optional<MovieRenderRequest> movie, RuntimeTravelRequest travel,
                      ::Desert::Audio::SoundClassRegistry& soundClasses, RuntimeStartup& startup,
                      Engine::Application* application );
#else
        RuntimeLayer( std::string scenePathOverride, Core::PlayRequest play,
                      ::Desert::Audio::SoundClassRegistry& soundClasses, RuntimeStartup& startup,
                      Engine::Application* application );
#endif
        ~RuntimeLayer();

        // The layer's boot phases, in boot order (the plan rows after ApplicationStartupPhases): one table that the
        // boot steps take their keys and labels from.
        [[nodiscard]] static std::vector<Core::StartupPhaseSpec> StartupPhases();

        [[nodiscard]] Common::BoolResultStr OnAttach() override;
        [[nodiscard]] Common::BoolResultStr OnDetach() override;
        [[nodiscard]] Common::BoolResultStr OnUpdate( const Common::Timestep& ts ) override;
        [[nodiscard]] Common::BoolResultStr OnUIRender() override;
        /// WHILE THE LOADING PRESENTER HOLDS WITH SKIPPED FRAMES (Core/LoadingPresenter.hpp, held by the
        /// application since the swap chain) the application calls this instead of OnUpdate/OnUIRender: the boot
        /// advances a slice, the authored screen is composed and handed to the presenter, and the hold turns to
        /// world frames, so from the next iteration this layer's frames run while the presenter keeps presenting.
        void OnCoverTick() override;
        bool                                OnMouseScrolled( Common::MouseScrolledEvent& scroll );
        bool                                OnKeyTyped( Common::KeyTypedEvent& typed );
        bool                                OnKeyPressed( Common::KeyPressedEvent& key );
        bool                                OnKeyReleased( Common::KeyReleasedEvent& key );
        bool                                OnMouseButtonPressed( Common::MouseButtonPressedEvent& button );
        bool                                OnMouseButtonReleased( Common::MouseButtonReleasedEvent& button );
        /// The frame is out. It counts presented frames in every build; in a development build it is also
        /// the half of the unattended capture that COLLECTS — see RuntimeShot.hpp.
        void OnFramePresented() override;

    private:
        // THE LOAD HALF OF THE WORLD'S TRAVEL, SLICED (m_SceneSwitch): handed `path` by TickTravel at the head of
        // OnUpdate, it lays out the steps - the read and the parse on a worker while the running level still plays,
        // the target level's own loading screen shown, then teardown (systems survive Clear()), deserialise, the
        // polled closure, Init, BeginPlay, streaming and the gate - and OnUpdate advances them a slice per tick.
        // A refusal before teardown leaves the running level untouched.
        Common::BoolResultStr BeginSceneSwitch( const std::string& path );
        void                  AdvanceSceneSwitch();
        void                  EndSceneSwitch();
        // The attach's wait for StartRegistryRead's result, then the sound classes; both timed in the log.
        [[nodiscard]] Common::BoolResultStr LoadRegistryAndClasses();
        // The boot's slice of this tick; a refusal is logged once and closes the application with 1.
        [[nodiscard]] Common::BoolResultStr AdvanceBoot();
        // The present's programs resolve (the ShaderBoot adopts them first): the present can be built.
        [[nodiscard]] static bool PresentProgramsReady();
        // The present's resources, built once the programs exist and the target does; the build's refusal returned.
        [[nodiscard]] Common::BoolResultStr EnsurePresent();
        // What the frame composes into: the movie's target, else the swapchain's composite framebuffer.
        [[nodiscard]] std::shared_ptr<Graphic::Framebuffer> ComposeTarget() const;
        // The step bodies the boot and a scene switch share: one implementation each.
        [[nodiscard]] Core::SlicedBody                       ClosureBody();
        [[nodiscard]] Core::SlicedBody                       RendererBuildBody();
        [[nodiscard]] std::function<Common::BoolResultStr()> StreamBody();
        // A key or mouse button of the game's window, into the local player's key state.
        void InputPlayerKey( const Input::InputKey& key, bool pressed );

    private:
        std::string          m_ScenePathOverride;
        Core::PlayRequest    m_PlayRequest;
        Engine::Application* m_Application = nullptr;
        ::Desert::Audio::SoundClassRegistry& m_SoundClasses; // the application's (RuntimeApp)

        std::shared_ptr<Assets::AssetManager> m_AssetManager;
        // The boot's own record: one named, timed stage per boot function, plus the systems and the scene load.
        // A MEMBER AND NOT A LOCAL IN OnAttach, because the summary is logged after the scene has loaded
        // and a local would have gone out of scope with the stage list in it.
        RuntimeStartup& m_Startup; // the application's (RuntimeApp)

        // THE BOOT, ONE STEP PER TICK (Core::BootSequence): built by OnAttach, advanced by OnUpdate under a budget,
        // so the window is pumped and the loading screen presented while the content loads.
        bool                                             m_ShadersReady = false; // the present's shaders exist
        bool                                             m_WorldBegun   = false; // the gate has the world
        bool                                             m_BootFailed   = false;
        std::string                                      m_ScenePath;
        bool                                             m_SceneExists = false;
        std::optional<Core::CookedWorldStart>            m_World;     // the worker read's result, to the streamer
        std::string                                      m_SceneJson; // the always-loaded cell or the .desce text
        std::unique_ptr<Core::LoadableScene>             m_SwitchScene; // a switch's parse, until it deserialises
        // Declared after every member a boot step writes: destroyed first, so a worker still in flight is
        // waited for while what it writes is alive.
        std::unique_ptr<Core::BootSequence>              m_BootSequence;
        std::unique_ptr<Assets::ShaderBoot>              m_ShaderBoot;           // while the shader step runs
        // A level switch in flight (BeginSceneSwitch), same rule: after what its worker writes.
        std::unique_ptr<Core::BootSequence> m_SceneSwitch;
        bool m_SwitchCovered = false; // the target level's screen is up: the running level is no longer shown
        bool m_SwitchShown   = false; // ... and a frame carrying it has been presented: teardown may begin
        bool m_SwitchOpened  = false; // the switched world is the gate's subject: the level ticks again
        std::vector<Assets::ContentRegistry::ClosureRow> m_SceneClosure;  // the first level's dependency closure
        std::vector<Assets::ContentRegistry::ClosureRow> m_ClosurePolled; // its rows the boot waits for
        bool                                             m_ClosureStarted = false;
        void                                             BuildBootSequence();
        void                                             FinishBoot();
        void                                             ApplyPendingUICompositeResize();

        // The library the boot's "Indexing animation clips" stage fills (Assets::IndexAnimationClips).
        std::unique_ptr<Animation::AnimationLibrary> m_AnimationLibrary;
        // QualityBoot::Start's answer, taken in the constructor (before the renderer) and returned by OnAttach.
        Common::BoolResultStr                        m_QualityStart = Common::MakeSuccess( true );
        std::unique_ptr<Graphic::SceneRenderer>      m_SceneRenderer;
        std::shared_ptr<Core::Scene>                 m_Scene;
        // A partitioned world keeps only the camera's neighbourhood in the ECS (WorldStreamer.hpp); null for a
        // world without a WorldPartition block. Reset before the scene it streams is cleared.
        std::unique_ptr<Core::WorldStreamer> m_WorldStreamer;
        double                               m_WorldStreamClock = 0.0; // seconds of play, for retries

        // The present path: one graph node into the UI composite (m_UIComposite) blits the scene's final image
        // with a fullscreen triangle, then draws the UI + splash with the engine's own Render2D batcher; one
        // display-encode node then writes the imported back buffer. Lazily created on the first present.
        std::unique_ptr<Graphic::Render2D::Render2D> m_Render2D;

        // The offscreen worlds behind this game's render-texture UI elements (Ю16). HERE and not only in
        // the editor: this is the process that ships, and an element that works while authoring and draws
        // magenta in the pak is the worse of the two outcomes. unique_ptr and not by value for the same
        // reason m_Render2D is — the header forward-declares the Render2D namespace rather than pulling
        // the batcher in, and this type owns Scenes and SceneRenderers behind it.
        std::unique_ptr<Graphic::Render2D::UIRenderTextureCache> m_UIRenderTextures;
        // THE UI COMPOSITE (SDR-10BIT-DITHER, UE Slate: the UI is composed in its own target, then one pass writes
        // the back buffer). RGBA16F at the size of the target the frame is composed for: the scene blit and every
        // 2D batch draw into it, and only the display encode (m_EncodePipeline, SwapchainBlit with the dither)
        // writes the back buffer / movie target, so nothing blends over the dithered, quantised write.
        std::shared_ptr<Graphic::Framebuffer> m_UIComposite;
        // Scene blit into m_UIComposite (SwapchainBlit with no dither: a copy).
        std::shared_ptr<Graphic::GraphicsPipeline>   m_BlitPipeline;
        std::unique_ptr<Graphic::MaterialExecutor>   m_BlitExecutor;
        // The present node's blit block (RDG-FAULT1), keyed on m_BlitPipeline's shader.
        Graphic::ShaderBindingLayoutCache            m_BlitLayout;
        // The display encode: m_UIComposite -> the back buffer (or the movie target), dithered to one code.
        std::shared_ptr<Graphic::GraphicsPipeline>   m_EncodePipeline;
        std::unique_ptr<Graphic::MaterialExecutor>   m_EncodeExecutor;
        Graphic::ShaderBindingLayoutCache            m_EncodeLayout;
        bool                                         m_PresentReady  = false;
        bool                                         m_PrevMouseDown = false; // for the click (down->up) edge
        float                                        m_ScrollAccum   = 0.0f;  // wheel delta since last present
        std::string                                  m_TypedText;             // chars typed since last present
        QualityMenu                 m_QualityMenu; // Esc: anti-aliasing and quality, applied live
        std::vector<UI::UIKeyEvent> m_UIKeys; // key presses since last present, in order (UIInput::Keys)
        entt::entity                                 m_FocusedUI     = entt::null; // the focused control (or null)

        // The player's one view: hover and tween clocks, the elected hot element, the drag, and one screen
        // stack per canvas the level holds. It rebinds itself when a "scene:" button loads another scene, so
        // entity ids from the old registry never answer for the new one, and a canvas destroyed mid-level
        // takes its cell with it.
        // The engine resources this view draws with; declared first, so it outlives the view built on it.
        UI::RegistryUICanvasResources m_UIResources;
        UI::UIViewContext             m_UIView{ m_UIResources };
        // This frame's step, recorded by OnUpdate for the UI walk in OnUIRender (which is handed no time):
        // UI::BeginUIFrame advances the view by exactly the step the host ticked, not by a clock of its own.
        float m_UIFrameDtSeconds = 0.0f;

        Common::BoolResultStr InitPresent( const std::shared_ptr<Graphic::Framebuffer>& swapFb );
        // (Re)allocates m_UIComposite at @p width x @p height and rebuilds what is built against its render
        // pass (the scene blit, the Render2D pipelines). At the safe point only (OnUpdate, before recording).
        Common::BoolResultStr ResizeUIComposite( uint32_t width, uint32_t height );

        // Scene::Resize destroys GPU resources — deferred to the top of OnUpdate (same rule as the
        // editor's viewport panel).
        std::optional<std::pair<uint32_t, uint32_t>> m_PendingResize;
        // The composed target's new size, for m_UIComposite (ResizeUIComposite), applied at the same point.
        std::optional<std::pair<uint32_t, uint32_t>> m_PendingUICompositeResize;

        // THE MOVIE RENDER (--render-movie, MovieRender.hpp). Set, the frame is composed into m_MovieTarget —
        // an offscreen framebuffer of the requested size — instead of the swapchain, and every frame drawn
        // after the content gate opened is read back and written as the next numbered PNG. Absent from a
        // Shipping build, with the flag.
#if DESERT_DEV_INSTRUMENTS
        std::optional<MovieRenderRequest>     m_Movie;
        std::shared_ptr<Graphic::Framebuffer> m_MovieTarget;
        uint32_t                              m_MovieFrame      = 0;     // index of the next PNG
        bool                                  m_MovieFrameDrawn = false; // this frame showed the world -> write it
        Common::BoolResultStr                 InitMovieTarget();
        void                                  CollectMovieFrame();
#endif
        uint32_t                                     m_LastWidth = 0, m_LastHeight = 0;

        // ===== THE STATE A SHIPPING GAME NEEDS AND DID NOT HAVE =====
        //
        // Demand-driven loading moved the read of the world's content out of the boot and into the first
        // frame that asks for it. The editor covers those frames with the loading overlay it already had;
        // this host had nothing, so the first frames of a packaged game could present a world whose sky
        // had not landed — and a volumetric cloud with no volume falls back to a PROCEDURAL sky, which
        // is a picture, not an error. Nothing would have been logged and nothing would have looked
        // broken. That is the worst shape a deficit can take, and it is the one a player gets.
        //
        // Constructed `Loading` on purpose: this process exists in order to read a world, and a gate
        // that defaulted to `Ready` would present exactly the frames it was added to cover. The rule
        // that closes it lives in one place for both hosts — Engine/Assets/ContentGate.hpp.
        Assets::ContentGate m_Content{ Assets::ContentState::Loading };

        /// How many world frames ran while the loading presenter held the screen (they present nothing); what the
        /// settle log reports.
        uint32_t m_CoveredFrames = 0;

        // ===== THE LOADING SCREEN (Project::LoadingScreenSettings: the project default, a level's override) =====
        // One picture, composed on workers (UI::LoadingScreenComposer), shown by the application's LOADING
        // PRESENTER (Core/LoadingPresenter.hpp) from its own thread while the screen covers: the world frames
        // under it present nothing, so no stall of this thread reaches the screen. A level switch composes the
        // TARGET level's screen. After the hand-back the game frames draw the same picture with this host's
        // Render2D (UI::LoadingScreenPainter) for the fade only. The composer lives while a screen is up (the art
        // it decoded with it) and goes when its fade has ended.
        std::unique_ptr<UI::LoadingScreenComposer>      m_LoadingComposer;
        UI::LoadingScreenPainter                        m_LoadingPainter; // the fade's
        std::shared_ptr<const UI::LoadingScreenPicture> m_Picture; // the newest picture, until the painter has it
        bool m_PictureTaken = false; // the presenter has a picture of the current screen
        // The first level's screen, read on a worker at attach (its scene file's override, else the project's).
        std::future<Common::ResultStr<Project::LoadingScreenSettings>> m_BootScreenRead;
        Core::BootCover* m_Cover = nullptr; // the application's; released before this layer (the report reads it)
        Core::LoadingPresenter* m_Presenter = nullptr; // the application's; this layer holds and releases it
        uint32_t                m_TipStart  = 0;       // the launch's first tip (LaunchTipStart)
        Core::StartupClock::time_point                m_LoadingSince{}; // the screen's clock: tips, minimum, motion
        std::optional<Core::StartupClock::time_point> m_FadeStart;      // the first game frame after the hand-back
        float m_LoadingFraction = 0.0f;
        bool  m_ScreenCovers    = true; // the loading screen covers this tick (the presenter holds it, as for the movie)
        float m_ScreenAlpha     = 1.0f; // 1 while it covers, then down the FadeOut
        // Takes the read, polls the composer, feeds the presenter, uploads the fade's picture, and decides
        // covering / fading for the tick.
        void TickLoadingScreen();
        // A fresh composer for a screen about to show (the boot's, a switch's).
        [[nodiscard]] std::unique_ptr<UI::LoadingScreenComposer> MakeLoadingComposer() const;
        /// The frame's side of the presenter, at the head of OnUIRender: held while the screen covers or the startup
        /// movie plays, released on the frame that presents again (the gate open and the movie over). True while
        /// held: the frame then records no present and holds no swap chain image.
        [[nodiscard]] bool SyncPresenterHold();
        /// THE HAND-BACK: the scene views are joined while the presenter still presents, then it is released (it
        /// returns after its last present); this frame's present is the game's first. The fade starts here.
        void ReleasePresenter();
        /// The fade into the first game frames: the picture at m_ScreenAlpha over the level.
        void DrawLoadingFade( Graphic::Render2D::DrawList2D& dl, float w, float h );

        /// Everything that must happen exactly once, on the tick the gate opens: the game starts. @p work is what the
        /// gate saw on that tick (its census is logged).
        void OnContentReady( const Assets::ContentWork& work );
        /// THE REVEAL, the first frame that draws the level: the preload is over from here (SyncLoadLedger).
        void NoteBootRevealed();
        bool m_BootRevealed = false;

        // Counted in frames this host has PUT OUT, from 1 (one under the presenter carries no image). NOT part of
        // the capture: the loading-state log line reports it in every configuration, which is why it stays outside
        // the guard below.
        uint32_t m_PresentedFrames = 0;
        // Frames that showed the world (not the loading screen, not a startup movie): what --shot-frames counts.
        uint32_t m_GameFrames     = 0;
        bool     m_FrameShowsGame = false; // the frame being built / just presented is one of them
        bool     m_FrameDrawsGame = false; // ... or the level under the screen's fade
        bool     m_FrameCovered   = false; // the frame ran under the presenter: it presented nothing

        // ===== Unattended capture of the PRESENTED frame (--shot / --shot-frames, --boot-shot, --travel) =====
        // A game frame's copy is recorded into its command buffer at the tail of OnUIRender, read back in
        // OnFramePresented and written as PNG on a worker; a loading frame is the presenter's, captured by
        // LoadingPresenter::CaptureNextPresent. Absent from a Shipping build — see RuntimeShot.hpp.
#if DESERT_DEV_INSTRUMENTS
        enum class BootShotState : uint8_t
        {
            Waiting,
            Recorded,
            Collected
        };
        // THE SERIES (--shot-count): frame m_ShotNext of it is recorded on game frame Frames + m_ShotNext and
        // written at its present; m_ShotNext == Count = the series is over (the frames presented before Close
        // lands record nothing). A pending frame is recorded and not yet written.
        uint32_t      m_ShotNext          = 0;
        bool          m_ShotPending       = false;
        // THE SHOT CLOCK: --shot-frames, --shot-hold and the series count game frames from the first one on which
        // no pipeline (engine or material) is compiling and the frame before started none. Material pipelines do
        // not hold the reveal (PipelineBuilds.hpp), so a game frame counted from the reveal can still draw grass
        // and ground with the default surface; a measurement must photograph the world it asked for.
        std::optional<uint32_t> m_ShotSettledAt;      ///< m_GameFrames before the first settled game frame
        uint64_t           m_ShotCompilesStarted = 0; ///< pipeline compiles started, seen at the last game frame
        [[nodiscard]] bool ShotClockRuns() const
        {
            return m_ShotSettledAt.has_value();
        }
        [[nodiscard]] uint32_t ShotFrames() const
        {
            return m_ShotSettledAt ? m_GameFrames - *m_ShotSettledAt : 0;
        }
        void          AdvanceShotClock();
        bool          m_HoldPressed       = false; ///< --shot-hold's key is down (pressed through the window)
        double        m_SwayY             = 0.0;   ///< --shot-sway's cursor height sent so far
        uint32_t      m_SwayFrames        = 0;     ///< --shot-sway's game frames swayed so far
        BootShotState m_BootShot          = BootShotState::Waiting;
        bool          m_BootReportWritten = false;
        // Milliseconds from the process start (RuntimeStartup::ProcessStart).
        double m_FirstLoadingMs   = 0.0; // the authored picture first handed to the holding presenter
        double m_CoverHandoffMs   = 0.0; // this layer's first tick: the presenter has presented before it
        double m_FirstGameFrameMs = 0.0; // the first present that drew the level
        int    m_ShotExitCode     = 0;   // a failed loading shot or report fails the run at its close
        // The loading shots' writes (LoadingPresenter::CaptureNextPresent): readable once CapturePending is false.
        std::shared_ptr<const Common::BoolResultStr> m_BootShotWrite;
        std::shared_ptr<const Common::BoolResultStr> m_TravelLoadingShotWrite;
        Core::StartupClock::time_point               m_PictureHandedAt{}; // the current screen's first picture
        // The game shots' PNG writes, posted to workers; FinishShotsAndClose waits for them.
        std::vector<std::future<Common::BoolResultStr>> m_ShotWrites;
        // The presenter's longest gap over the boot's holds, read at each hand-back ('presenter:<stage>').
        std::optional<std::pair<double, std::string>> m_BootPresenterGap;
        // THE MEASURED TRAVEL (--travel): opened after the game shot, timed from Open to the travelled frame.
        RuntimeTravelRequest                          m_Travel;
        BootShotState                                 m_TravelLoadingShot = BootShotState::Waiting;
        BootShotState                                 m_TravelShot        = BootShotState::Waiting;
        bool                                          m_TravelArrived     = false; // the switch opened the level
        std::optional<Core::StartupClock::time_point> m_TravelStart; // set while the travel is measured
        // This host's last present, or the presenter's hand-back (its last present): the gaps count from it.
        Core::StartupClock::time_point m_LastPresentAt{};
        double      m_HostGapMs = 0.0; // the longest gap between this host's presents before the first game frame
        std::string m_HostGapAt;       // ... and the step it fell in
        std::optional<std::pair<double, std::string>> m_BootGap; // the report's longest gap, frozen at its first write
        double m_TravelLoadingMs = 0.0, m_TravelGapMs = 0.0, m_TravelFrameMs = 0.0;
        // THE STARTUP MOVIE'S TIMES (from the process start, 0 = none shown) and the world frames run under it.
        double   m_MovieStartMs          = 0.0;
        double   m_MovieEndMs            = 0.0;
        uint64_t m_WorldFramesUnderMovie = 0;
        // LOAD-ROOT: the movie's pictures and sound once it is over; the moment the world began (the boot step that
        // set m_WorldBegun, from the process start); the world frames run while the presenter held the screen; and
        // the presenter's longest wait for its own frame slot over the boot's holds, kept at each hand-back.
        Core::LoadingMovieStats m_MovieStats;
        double                  m_WorldOpenMs           = 0.0;
        uint64_t                m_WorldFramesUnderCover = 0;
        double                  m_BootSlotWaitMs        = 0.0;
        // THE WATCH AFTER THE REVEAL (BootReport::kWatchAfterRevealMs): the counters at the first game frame, and
        // what they grew by over the window, taken once when it ends.
        Assets::ContentCounters m_RevealCounters;
        Assets::ContentCounters m_AfterReveal;
        bool m_SeriesAwaitsReport = false; ///< the shot series ended inside the window: it ends with the report
        /// The end of a finished shot series: the measured travel if one was asked, else the close.
        void EndShotSeries();
        /// The game frame's read-back on this thread; its PNG is written on a worker (m_ShotWrites).
        [[nodiscard]] Common::BoolResultStr WriteCapturedFrame( const std::string& file );
        void                                WriteBootReportIfAsked();
        void                                BeginMeasuredTravel();
        void                                MeasureTravelPresent( double gapMs );
        /// Recorded into the command buffer if this game frame is the one asked for. Nothing otherwise.
        void RecordShotIfDue();
        /// --shot-aa: the method set the way the quality menu sets it; an unknown name refuses the start.
        [[nodiscard]] Common::BoolResultStr ApplyShotAntiAliasing() const;
        /// --shot-hold: the key pressed or released through the window's own GLFW key callback, so it reaches
        /// the player by the path a real key takes (OnKeyPressed -> InputPlayerKey).
        void SendHeldKey( bool pressed );
        void SendSway();
        /// Under the presenter: asks it for the loading shot that is due, if any.
        void RequestLoadingShotIfDue();
        /// The loading shots whose writes have finished: their results, into the exit code.
        void CollectLoadingShots();
        /// Waits (bounded) for the presenter's capture in flight; false when it did not finish.
        [[nodiscard]] bool WaitLoadingCapture();
        /// The end of a measured run: every posted write waited for and checked, then the application closes.
        void FinishShotsAndClose();
#endif

        // ===== THE STARTUP MOVIE (Config/Game.json StartupMovies; UE Project Settings ▸ Movies) =====
        // Opened at the attach and played by the loading presenter from its next present (Core/LoadingMovie.hpp):
        // decoded, converted and presented off this thread, so the whole boot and the world's settle run under it.
        // This layer only opens it, tells it the world is resident, passes the player's press, and reveals the
        // world once the gate is open AND the movie is over. Kept until this layer sees it finished.
        std::shared_ptr<Core::LoadingMovie> m_StartupMovie;
        // THE JOB WORKERS YIELD TO THE MOVIE while it plays (LOAD-ROOT D5): BelowNormal from the movie's open to the
        // tick this layer sees it finished, or to the close. The movie's decoder threads are Normal; the boot's
        // shader and read jobs that share the cores with them wait instead of the picture and the sound.
        std::optional<Common::WorkerPriorityScope> m_JobsYieldToMovie;
        bool m_RevealFromMovie = false; // the gate opened under the movie: the reveal cuts from it, with no fade
        void OpenStartupMovie();
        /// Once the movie is over: its times kept for the report, the reference dropped.
        void ObserveStartupMovie();
        /// A key or a button while the movie plays (@p press names it for the log); not before its first picture.
        void RequestMovieSkip( const std::string& press );
        /// What a covered frame (loading screen, startup movie) does with input: drops it, so nothing
        /// pressed during the cover reaches the first frame the player can see.
        void DiscardHeldInput();
    };
} // namespace Desert::Player
