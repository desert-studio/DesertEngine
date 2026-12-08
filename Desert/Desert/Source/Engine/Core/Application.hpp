#pragma once

#include <chrono>
#include <filesystem>
#include <memory>

#include <string>
#include <vector>
#include <optional>
#include <cstdint>
#include <unordered_set>

#include <Common/Core/Singleton.hpp>
#include <Common/Core/LayerStack.hpp>
#include <Engine/Graphic/Rhi/RhiSelection.hpp>

#include <concepts>
#include <type_traits>
#include <Common/Core/Events/EventTree.hpp>
#include <Common/Core/Events/WindowEvents.hpp>
#include <Common/Core/Subsystems/SubsystemCollection.hpp>
#include <Common/Core/Core.hpp>

#include "EngineStats.hpp"
#include <Engine/Core/Window.hpp>
#include <Engine/Core/DisplaySettings.hpp>
#include <Engine/Core/FramePacer.hpp>
#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Core/Device.hpp>

#include <Engine/Core/WindowCloseGate.hpp>
#include <Engine/Graphic/RendererContext.hpp>

// THE ENGINE CORE KNOWS NOTHING ABOUT ANY INTERFACE TOOLKIT. `<Engine/imgui/ImGuiLayer.hpp>` was
// included here, which is how Dear ImGui reached every consumer of the engine — the packaged Runtime
// included: Application.hpp is the header every layer host opens. The per-frame UI hook it drives is
// `Common::Layer::OnUIRender`, and what a layer draws in it is the layer's business (the Editor records
// ImGui; the Runtime records its own Render2D batches).

// Forward declarations: Application.hpp is opened by every layer host, StartupProgress.hpp pulls <map>, <mutex>,
// <functional> and ResultStr.
namespace Desert::Core
{
    class StartupProgress;
    struct StartupPhaseSpec;
    class BootCoverHost;
    class LoadingPresenter;
} // namespace Desert::Core

namespace Desert::Engine
{
    struct ApplicationInfo
    {
        std::string Title;
        // Window mode, size, VSync and frame rate limit at creation; VSync joins machine.json's pacing through
        // Settings::ResolvePresentPacing before the swapchain is created. The packaged game passes its
        // Settings::GameUserSettings::Display (Runtime/Source/Main.cpp); the editor states its own.
        DisplaySettings Display;
        // false = THIS APPLICATION DRAWS ITS OWN TITLE BAR, and the OS is asked for no frame at all. The
        // editor sets it (its menu bar already carries the project, the level and the window's commands,
        // so the system bar above it was a second title bar over the same window); the packaged Runtime
        // leaves it true, because a game has no menu bar to put there and would lose the close button.
        bool Decorated = true;
        // true = THE APPLICATION SHOWS THE WINDOW ITSELF, BEHIND THE BOOT COVER (Core/BootCover.hpp): the project's
        // authored loading screen is composed on a worker and the window goes on screen with it already painted.
        // false = the host shows it (Window::Show): the editor does, from behind its splash. Every window is
        // created hidden either way (WindowSpecification).
        bool Visible = true;
        // THE PROCESS START (Core::StartupClock, a steady_clock; the host stamps it first thing in main): the boot
        // cover's FirstPictureMs counts from it. Unset with Visible = true is said as a warning and the cover counts
        // from the Application's constructor, which hides what the process spent before it.
        std::optional<std::chrono::steady_clock::time_point> ProcessStart;
        // THIS HOST'S machine.json (Common::Settings::MachineSettings). Loaded by the Application BEFORE the
        // device is created, because the device reads it (HideRayTracing, NO-RT); QualityBoot::Start later starts
        // the quality from the store already loaded and refuses a different path. The editor's is beside
        // editor.json (ProjectContext::ConfigDirectory), the game's in the player's per-product directory
        // (Settings::GameUserDirectory). Empty = an application with no machine store (the struct defaults).
        std::filesystem::path MachineSettingsFile;
        // The host's command-line preferences (--rhi, --adapter, --device-profile); the Application adds
        // machine.json's and resolves them once, before the window (Engine/Graphic/Rhi/RhiSelection.hpp).
        Graphic::RhiSelectionInputs Rhi;
        // The host's start progress, which this constructor reports its phases to (ApplicationStartupPhases).
        Core::StartupProgress* Startup = nullptr; // non-owning; the host's (null: nobody watches)
    };

    // The phases the Application constructor begins, in order: the engine's half of the host's start plan.
    std::vector<Core::StartupPhaseSpec> ApplicationStartupPhases();

    class Application;

    void CreateSubsystems( Common::SubsystemCollection<Application>& collection );

    class Application
    {
    public:
        Application( const ApplicationInfo& appInfo );
        // Virtual because main owns the concrete app through a std::unique_ptr<Application> (see
        // EntryPoint.hpp): a non-virtual destructor there would destroy the base and leak the derived part.
        virtual ~Application();

        const auto& GetEngineStats() const
        {
            return m_EngineStats;
        }

        virtual void OnCreate()  = 0;
        virtual void OnDestroy() = 0;

        /// Takes ownership of @p layer and attaches it. `PopLayer` is gone: it was called from nowhere,
        /// it deleted nothing, and under ownership it would have been a silent destroy (see LayerStack).
        template <std::derived_from<Common::Layer> ConcreteLayer>
        void PushLayer( std::unique_ptr<ConcreteLayer> layer )
        {
            static_assert( !std::is_same_v<ConcreteLayer, Common::Layer>,
                           "a layer joins the event tree as its concrete type; a Common::Layer pointer hides its "
                           "handlers" );
            if ( !layer )
                return;
            ConcreteLayer&            concrete = *layer;
            const Common::EventNodeId node     = m_Events.Attach<ConcreteLayer>( m_WindowEventNode, concrete );
            concrete.JoinEvents( Common::EventNodeLink( m_Events, node ) );
            if constexpr ( Common::ReceivesEvents<ConcreteLayer> )
            {
                m_Events.SetFocus( node );
                m_Events.SetHovered( node );
            }
            AttachLayer( std::move( layer ) );
        }

        [[nodiscard]] Common::EventTree& Events()
        {
            return m_Events;
        }

        template <typename T>
        [[nodiscard]] T* GetSubsystem() const
        {
            return m_EngineSubsystems ? m_EngineSubsystems->template Get<T>() : nullptr;
        }

        bool OnWindowClosed( Common::EventWindowClose& close );

        const auto& GetWindow() const
        {
            return m_Window;
        }

        // The frame rate limit Run() holds every frame to — Settings::ApplyGameUserSettings's door to it.
        [[nodiscard]] FramePacer& GetFramePacer()
        {
            return m_FramePacer;
        }

        void Run();

        /// Process exit status when the run ended because the GPU device was lost. Distinct from 1 (a
        /// layer or a frame failed for a reason inside this program) so that a script, or a person reading
        /// a CI log, can tell "someone else's GPU reset took us with it" from "we are broken". 133 — what
        /// the abort inside VK_CHECK_RESULT used to produce — meant neither of those things.
        static constexpr int kExitDeviceLost = 3;

    public:
        // OFFLINE TIME (UE: FApp::SetUseFixedTimeStep / SetFixedDeltaTime, what Movie Render Queue drives).
        // Set, every frame's Timestep is exactly @p seconds however long the frame took, so frame N of a
        // capture sits at N * seconds of world time on every machine and every run. Unset = wall clock.
        void SetFixedDeltaTime( std::optional<float> seconds )
        {
            m_FixedDeltaTime = seconds;
        }
        NO_DISCARD std::optional<float> GetFixedDeltaTime() const
        {
            return m_FixedDeltaTime;
        }

        // WALL TIME THAT WAS NOT A FRAME: the next frame's Timestep leaves out @p seconds. The script debugger
        // halts the world inside a frame (a breakpoint); without this the first frame after the resume would
        // carry the whole stop as its delta, and every mover would jump by the seconds the user spent reading
        // variables — UE's world likewise does not age while a Blueprint breakpoint holds it.
        void ExcludeFromNextTimestep( float seconds )
        {
            m_ExcludedSeconds += seconds;
        }

        // Ends the run loop after the current frame. Used by the editor's screenshot mode, which renders a
        // fixed number of frames and leaves.
        //
        // @p exitCode becomes the process exit status (see EntryPoint.hpp). It exists because a capture
        // that could not write its PNG used to log the error and then exit 0: a caller reading the exit
        // code was told the shot succeeded. A false success is worse than a false failure — it is the one
        // a script cannot notice.
        void Close( int exitCode = 0 )
        {
            m_IsRunningApplication = false;
            m_ExitCode             = exitCode;
        }

        /// The owner of the OS frame's close (the editor's unsaved-changes question). See WindowCloseGate.
        NO_DISCARD Core::WindowCloseGate& GetCloseGate()
        {
            return m_CloseGate;
        }

        NO_DISCARD int ExitCode() const
        {
            return m_ExitCode;
        }

        // Non-empty when construction stopped before a device existed (e.g. DeviceCaps refused the GPU);
        // EntryPoint then runs nothing and returns ExitCode().
        NO_DISCARD const std::string& StartupRefusal() const
        {
            return m_StartupRefusal;
        }

    private:
        void Init();
        void Destroy();

        // Reports a layer's failed result once per distinct (stage, layer, message). See the definition
        // for why the deduplication is not an optimisation.
        void ReportLayerFailure( const char* stage, Common::Layer* layer, const std::string& error );

        /// TRUE when the device is lost, having asked the run to end with kExitDeviceLost. Called at each
        /// of the three points in the loop where a frame can fail, so that the loop stops at whichever one
        /// discovers the loss rather than carrying on to the next.
        NO_DISCARD bool EndRunOnDeviceLoss( const char* stage );
        // Boot step 6c: the held cover's picture and progress go to the loading presenter, which is held to skip
        // frames; the cover paints until the presenter presents, then is released (LOADING-GAP-3 D6).
        void HandCoverToPresenter();

    private:
        void AttachLayer( std::unique_ptr<Common::Layer> layer );

        // MEMBER ORDER IS LOAD-BEARING. Members die in REVERSE declaration order, and the window owns the
        // swapchain, its framebuffers and their images — device-owned objects that must be released while
        // the device and the context's VMA allocator are still alive. Declared in the order below they are
        // destroyed window -> device -> context, which is the only order that holds.
        //
        // It used to be the exact opposite -- window declared first, context last -- and that is where the
        // exit-time SEGFAULT came from: VulkanImage2D::Release() dereferenced an already-expired renderer
        // context to reach the allocator. VulkanFramebuffer::Release() carries an `if (allocator)` guard
        // written to survive the same window; that guard is still load-bearing for the editor's
        // process-lifetime thumbnail caches, which are not released deterministically yet.
    private:
        Common::EventTree   m_Events;
        Common::EventNodeId m_ApplicationEventNode = m_Events.Attach<Application>( m_Events.Root(), *this );
        Common::EventNodeId m_WindowEventNode{};
        std::optional<Common::SubsystemCollection<Application>> m_EngineSubsystems;

        ApplicationInfo m_ApplicationInfo;

        bool m_IsRunningApplication = true;
        Core::WindowCloseGate m_CloseGate;
        int  m_ExitCode             = 0;
        std::optional<float>  m_FixedDeltaTime; // SetFixedDeltaTime: offline (movie) time, unset = wall clock
        std::string m_StartupRefusal;

        // Failures already reported by ReportLayerFailure, keyed on stage + layer + message. Not a
        // counter: a counter cannot tell a message that is still recurring from a new one.
        std::unordered_set<std::string> m_ReportedLayerFailures;

        std::shared_ptr<Graphic::RendererContext> m_RendererContext;
        std::shared_ptr<Device>                   m_Device;

        Common::LayerStack m_LayerStack;
        EngineStats        m_EngineStats;

    protected:
        std::shared_ptr<Window> m_Window;
        float                   m_ExcludedSeconds = 0.0f; // ExcludeFromNextTimestep, consumed by the next frame
        FramePacer              m_FramePacer;

    private:
        // THE BOOT COVER (Core/BootCoverHost.hpp): made with the window when ApplicationInfo::Visible, null for a
        // host that shows the window itself. Lives the Application's whole life - a layer still asks it for the
        // paint gap after it is released. Declared after m_Window so that it dies first - it holds the window.
        std::unique_ptr<Core::BootCoverHost> m_BootCover;
        // THE LOADING PRESENTER (Core/LoadingPresenter.hpp): made right after the swapchain (boot step 6b), it
        // presents every loading screen on its own thread. Released and destroyed first in ~Application, before
        // the renderer and the device stop; declared after m_Window so that it could never outlive it anyway.
        // m_OuterLoadingPresenter is the thread's ApplicationLoadingPresenter() before this one was installed.
        std::unique_ptr<Core::LoadingPresenter> m_LoadingPresenter;
        Core::LoadingPresenter*                 m_OuterLoadingPresenter = nullptr;
        // The main thread's keep-alive (MainThreadKeepAlive.hpp): installed once the window exists, its hooks the
        // window's KeepAlive and the cover's PaintDue. Declared after both so that it dies first - the hooks hold
        // the raw window and the raw cover.
        std::optional<Core::KeepAliveScope> m_KeepAlive;
    };

    Application* CreateApplicaton( int argc, char** argv );

    /// THE SLOW-TASK FRAME (LOAD-SHOW-c) — UE's `FSlowTask::TickProgress` ticking Slate from inside a blocking
    /// load. A layer that holds the main thread inside its `OnUpdate` (a scene open waiting for its reads) records
    /// whatever it wants seen into the frame that is open (the editor: its loading window only), then calls this:
    /// the open frame is submitted and presented, the frame boundary run and a new frame begun, exactly the
    /// loop's own Present -> PrepareNextFrame -> BeginFrame (the new frame's image is acquired late, at its
    /// back-buffer import), so the rest of the `OnUpdate` and the layers after it record
    /// into a frame as they would have. Main thread only; no events are processed and no layer is called. An
    /// error means the frame chain broke (the window or the device is gone) and the loop's next step reports it.
    [[nodiscard]] Common::BoolResultStr PresentInterimFrame( const Window& window );
} // namespace Desert::Engine
