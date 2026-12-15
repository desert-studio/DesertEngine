#include <Engine/Core/Application.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/DeviceLost.hpp>
#include <Engine/Graphic/Rhi/Rhi.hpp>
#include <Engine/Core/EngineRendererClient.hpp>
#include <Engine/Reflection/ReflectionRegistry.hpp>

#include <Engine/Core/BootCoverHost.hpp>
#include <Engine/Core/LoadingPresenter.hpp>
#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Graphic/PipelineBuilds.hpp>
#include <Engine/Graphic/SwapChainSurface.hpp>
#include <Engine/Settings/GameUserSettings.hpp>

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <future>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <Engine/Assets/AssetEviction.hpp>
#include <Engine/Core/SceneAssetRoots.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Graphic/ViewMemory.hpp>
#include <Engine/Graphic/ViewResources.hpp>

#include <Common/Core/EngineThread.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Profiler.hpp>
#include <Common/Settings/MachineSettings.hpp>

#include <algorithm>
#include <Common/Utilities/ProcessMemory.hpp>


#include <algorithm>
#include <chrono>
#include <format>
#include <thread>
#include <utility>
#include <Engine/Runtime/Services/Mesh/MeshService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>

namespace Desert::Engine
{
    // THE ENGINE'S HALF OF THE START'S PLAN: the phases this constructor begins, in order. The seconds are the
    // expectation with no history (the 11-27 Bistro start on Windows, SP-MODEL); a start with history uses the
    // longest of its last runs. None is counted: each says its running step as an item.
    std::vector<Core::StartupPhaseSpec> ApplicationStartupPhases()
    {
        using Core::PhaseCountKind;
        return {
             { "app.window", "Opening the window", 2.1, PhaseCountKind::Timed },
             { "app.instance", "Starting Vulkan", 7.4, PhaseCountKind::Timed },
             { "app.device", "Creating the device", 4.6, PhaseCountKind::Timed },
             { "app.renderer", "Starting the renderer", 2.2, PhaseCountKind::Timed },
        };
    }

    namespace
    {
        // The logging threshold of the slow-frame split (Application::Run, '[Frame]'): a frame longer than this
        // writes where its time went.
        constexpr double kSlowFrameMs = 100.0;

        // THE BOUND OF THE COVER -> PRESENTER HAND-OFF (LOADING-GAP-3 D6): the presenter presents every
        // kLoadingPresentPeriodMs and its first present carries one picture upload; a presenter that has not
        // presented within this many periods is said as an error and the cover is released anyway - the cover
        // would otherwise stay over a window the swapchain presents into.
        constexpr double kHandOffBoundMs = 125.0 * Core::kLoadingPresentPeriodMs;

        // The Application's loading presenter on its thread (Core::ApplicationLoadingPresenter), installed by the
        // Application that owns it and restored at its destruction; a nested Application restores the outer one,
        // as BootCoverHost and KeepAliveScope do.
        thread_local Core::LoadingPresenter* t_LoadingPresenter = nullptr;

        // What the cover's stage line says while a phase runs: the phase's label in ApplicationStartupPhases.
        std::string PhaseLabel( const std::string_view key )
        {
            const std::vector<Core::StartupPhaseSpec> phases = ApplicationStartupPhases();
            const auto found = std::ranges::find( phases, key, &Core::StartupPhaseSpec::Key );
            DESERT_VERIFY( found != phases.end(), "'{}' is not a phase of ApplicationStartupPhases", key );
            return found->Label;
        }

        // THE BRING-UP JOB (RUNTIME-BOOT-SHOW D2; UE's FSlowTask keeps Slate ticking the same way). The device
        // bring-up holds a thread for seconds; run on the main thread it left the window unanswered for that long
        // and Windows marked it "Not Responding". @p work runs as one job of the JobSystem (the pool has nothing
        // else to run this early) while the calling (main) thread answers the OS and lets @p follow show where the
        // work is (its phase, the boot cover's stage, bar and motion) every kBootCoverPeriodMs - inside the
        // keep-alive's bound, so the cover's motion paints on its period; returns once the work has finished. The
        // work's results travel in what it captured: an error is a value there, read by the caller afterwards.
        template <typename Work, typename Follow>
        void RunWhileMainThreadAnswers( Work& work, Follow& follow )
        {
            static_assert( std::is_nothrow_invocable_v<Work&>, "the bring-up work must be noexcept" );
            constexpr std::chrono::duration<double, std::milli> kWait{ Core::kBootCoverPeriodMs };
            static_assert( kWait <= Core::kKeepAlivePeriod, "the cover's period is inside the keep-alive's bound" );
            const std::future<void> finished =
                 Common::JobSystem::Get().Async( [&work]() noexcept { work(); }, Common::JobPriority::High );
            while ( finished.wait_for( kWait ) != std::future_status::ready )
            {
                Core::KeepMainThreadAlive();
                follow();
            }
            follow();
        }
    } // namespace

    Application::Application( const ApplicationInfo& appInfo ) : m_ApplicationInfo( appInfo )
    {
        // The host's progress, when it watches the start (the editor's splash; the Runtime passes none). A phase
        // the host's plan does not hold is a defect of the plan, said here; the start goes on.
        const auto beginPhase = [startup = appInfo.Startup]( const std::string_view key )
        {
            if ( !startup )
                return;
            if ( const auto begun = startup->BeginPhase( key ); !begun )
                LOG_ERROR( "[Startup] phase '{}' refused: {}", key, begun.GetError() );
        };
        beginPhase( "app.window" );

        // Which heap the process allocates from (DESERT_MIMALLOC): the A/B of the allocator reads this line.
        LOG_INFO( "[Memory] {}", Common::Utils::ReadProcessAllocator().Describe() );
        // THE GAME THREAD is the thread that builds the application and runs its loop (UE: GGameThreadId, the
        // thread FEngineLoop::PreInit runs on): named and raised here, and the process opts out of EcoQoS so a
        // run without focus keeps the clock of one with it (OS-SCHED-HYGIENE).
        Common::NameCurrentThread( "Game Thread", Common::ThreadPriority::AboveNormal );
        // Said once: the opt-out is the process's, and this is its one call.
        if ( const auto optedOut = Common::OptOutOfPowerThrottling(); !optedOut )
        {
            LOG_WARN( "[Threads] EcoQoS not opted out: {}", optedOut.GetError() );
        }
        else if ( !optedOut.GetValue() )
        {
            LOG_INFO( "[Threads] EcoQoS opt-out skipped: this Windows exports no SetProcessInformation" );
        }
        WindowSpecification windowSpec;
        windowSpec.Title     = appInfo.Title;
        windowSpec.Decorated = appInfo.Decorated;
        windowSpec.Mode      = appInfo.Display.Mode;
        // The two monitor-sized modes take their size from the monitor in the platform window's Init.
        if ( appInfo.Display.UsesResolution() )
        {
            windowSpec.Width  = appInfo.Display.ResolutionX;
            windowSpec.Height = appInfo.Display.ResolutionY;
        }
        m_FramePacer.SetLimit( appInfo.Display.FrameRateLimit );

        // THE STEPS SAY THEMSELVES: each numbered step below is one item of its phase, named on the splash with its
        // seconds while it runs (a null Startup is a start nobody watches).
        Core::WorkSink* const startupSink = appInfo.Startup;

        // 0. The machine's store, then the backend: the RhiSelection reads machine.json (Rhi, Adapter) and the
        // device is created from what it withholds (HideRayTracing); the backend comes before the window,
        // whose Init builds the swapchain through it.
        {
            const Core::ScopedWorkItem windowItem( startupSink, "window" );
            if ( !appInfo.MachineSettingsFile.empty() )
                ::Common::Settings::MachineSettings::Load( appInfo.MachineSettingsFile );
            // THE PRESENT PACING, RESOLVED ONCE (LOADING-GAP-3 D4): machine.json's pacing with the host's VSync. The
            // swapchain is created with it, so the apply at start (ApplyGameUserSettings) compares equal and the
            // first frame rebuilds nothing.
            windowSpec.Display =
                 Settings::ResolvePresentPacing( ::Common::Settings::MachineSettings::Get().Display, appInfo.Display );
            {
                Graphic::RhiSelectionInputs rhiInputs = appInfo.Rhi;
                rhiInputs.MachineRhi     = ::Common::Settings::MachineSettings::Get().Rhi;
                rhiInputs.MachineAdapter = ::Common::Settings::MachineSettings::Get().Adapter;
                auto selection           = Graphic::ResolveRhiSelection( rhiInputs );
                if ( !selection )
                {
                    m_StartupRefusal = selection.GetError();
                    LOG_ERROR( "[Rhi] cannot start: {}", m_StartupRefusal );
                    Close( EXIT_FAILURE );
                    return;
                }
                auto rhi = Graphic::CreateRhi( selection.GetValue() );
                if ( !rhi )
                {
                    m_StartupRefusal = rhi.GetError();
                    LOG_ERROR( "[Rhi] cannot start: {}", m_StartupRefusal );
                    Close( EXIT_FAILURE );
                    return;
                }
                LOG_INFO( "[Rhi] {}", Graphic::Describe( selection.GetValue() ) );
                Graphic::Renderer::CreateInstance().AttachRhi( rhi.ExtractValue() );
            }

            m_Window = Window::Create( windowSpec );
            m_WindowEventNode = m_Events.Attach<Window>( m_ApplicationEventNode, *m_Window );
            m_Window->SetEventTree( m_Events );
            m_Window->Init();

            // THE BOOT COVER (Core/BootCover.hpp): the window was created hidden; the cover composes the project's
            // loading screen on a worker and puts the window on screen with it already painted. A host that shows
            // the window itself (the editor, from behind its splash) has none.
            if ( appInfo.Visible )
            {
                if ( !appInfo.ProcessStart )
                    LOG_WARN( "[BootCover] the host gave no ApplicationInfo::ProcessStart; the cover's times count "
                              "from the Application's constructor and leave out what the process spent before it" );
                m_BootCover = std::make_unique<Core::BootCoverHost>(
                     *m_Window, appInfo.ProcessStart.value_or( Core::BootCoverHost::Clock::now() ) );
            }
        }

        // THE MAIN THREAD ANSWERS FROM HERE ON (RUNTIME-BOOT-SHOW): a start step that holds it calls
        // Core::KeepMainThreadAlive, which reaches the window's KeepAlive through this scope, and every call and
        // beat lets the boot cover paint what is due (its picture, its motion) until a layer releases it.
        std::function<void()> paintDue;
        if ( m_BootCover )
            paintDue = [cover = m_BootCover.get()] { cover->PaintDue(); };
        m_KeepAlive.emplace( [window = m_Window.get()] { window->KeepAlive(); }, std::move( paintDue ) );
        // A main thread waiting on a pipeline compile beats like any other main-thread wait (LOADING-GAP D2).
        Graphic::PipelineBuilds::Get().SetCallerWaitBeat( &Core::KeepMainThreadAlive );

        // THE PHASES THE BRING-UP JOB RUNS. The job says which one it has reached; the main thread begins it
        // on the host's progress (BeginPhase stays on the main thread), names it as the main thread's step and
        // gives it to the cover's stage line; every follow moves the cover's bar from the host's progress.
        struct BootPhase
        {
            std::string_view Key;
            std::string      Label;
        };
        const std::array<BootPhase, 3> bootPhases{ {
             { "app.instance", PhaseLabel( "app.instance" ) },
             { "app.device", PhaseLabel( "app.device" ) },
             { "app.renderer", PhaseLabel( "app.renderer" ) },
        } };
        std::atomic<size_t>            reachedPhase{ 0 }; // index into bootPhases; written by the bring-up job
        size_t                         followedPhase = 0;
        const auto                     enterPhase    = [&]( const size_t index )
        {
            beginPhase( bootPhases[index].Key );
            Core::SetMainThreadStep( bootPhases[index].Label );
            if ( m_BootCover )
                m_BootCover->SetStage( bootPhases[index].Label );
        };
        auto followPhases = [&]
        {
            const size_t reached = reachedPhase.load( std::memory_order_acquire );
            while ( followedPhase < reached )
                enterPhase( ++followedPhase );
            if ( !m_BootCover )
                return;
            // The host's progress is read on this thread alone until a layer takes it over (Sample has one
            // reader at a time).
            if ( appInfo.Startup != nullptr )
                m_BootCover->SetProgress( static_cast<float>(
                     appInfo.Startup->Sample( Core::StartupClock::now(), m_BootCover->MinVisibleStep() ).Fraction ) );
            // The screen's owner shows it: the cover while it is held, the loading presenter once it took over.
            if ( m_LoadingPresenter && m_LoadingPresenter->IsHeld() )
                m_LoadingPresenter->SetProgress( m_BootCover->Progress(), m_BootCover->Stage() );
            m_BootCover->PaintDue();
        };
        enterPhase( 0 );
        // The boot picture is composed with the first phase's stage line already in it.
        if ( m_BootCover )
            m_BootCover->StartBootPicture();

        // 1-5 OFF THE MAIN THREAD (the bring-up job): the Vulkan instance, the device and its allocators - the
        // seconds the main thread used to stand still for.
        // A REFUSED DEVICE IS AN ERROR WITH A LIST, NOT A CRASH. DeviceCaps names every required capability
        // the GPU lacks; construction stops once the job is over, EntryPoint sees StartupRefusal() and skips
        // OnCreate/Run, and the process ends with that message and a failing exit code. Not std::exit: worker
        // threads already exist (TeardownOrder.StdExitAppearsOnlyBeforeTheApplicationExists).
        std::optional<std::string> deviceRefusal;
        auto                       bringUpDevice = [&]() noexcept
        {
            // 1. Create RendererContext (Vulkan Instance)
            {
                const Core::ScopedWorkItem instanceItem( startupSink, "Vulkan instance" );
                m_RendererContext = Graphic::RendererContext::Create( m_Window );

                // 2. Partially initialize EngineContext
                EngineContext::CreateInstance().Initialize( m_Window, nullptr, m_RendererContext );
            }

            // 3. Create Device (the machine's store was loaded at step 0)
            reachedPhase.store( 1, std::memory_order_release );
            auto device = [startupSink]
            {
                const Core::ScopedWorkItem deviceItem( startupSink, "device" );
                return Device::Create();
            }();
            if ( !device )
            {
                deviceRefusal = device.GetError();
                return;
            }
            m_Device = device.ExtractValue();

            // 4. Register Device
            EngineContext::GetInstance().SetDevice( m_Device );

            // 5. Init Context (Allocators)
            const Core::ScopedWorkItem allocatorsItem( startupSink, "allocators" );
            m_RendererContext->Init();
        };
        RunWhileMainThreadAnswers( bringUpDevice, followPhases );
        if ( deviceRefusal )
        {
            m_StartupRefusal = *deviceRefusal;
            LOG_ERROR( "[Device] cannot start: {}", m_StartupRefusal );
            Close( EXIT_FAILURE );
            return;
        }

        // 6. THE SWAPCHAIN, IN TWO STEPS (Graphic/SwapChainSurface.hpp, LOADING-GAP-3 D3). Only the surface holds the
        // main thread (on macOS glfwCreateWindowSurface gives the content view its layer, which AppKit allows on
        // the main thread only), with a beat on each side; the swapchain itself - formats, present mode, images,
        // the ~270 ms the cover used to stand still for - is built as a job while this thread keeps the cover
        // painting.
        reachedPhase.store( 2, std::memory_order_relaxed );
        followPhases();
        Core::NoteMainThreadBeat();
        Core::SetMainThreadStep( "swap chain" );
        {
            const Core::ScopedWorkItem                swapChainItem( startupSink, "swap chain" );
            const std::shared_ptr<Graphic::SwapChain> swapChain = m_Window->GetWindowSwapChain();
            DESERT_VERIFY( swapChain != nullptr, "The window made no swapchain at Init" );
            const auto surface = Graphic::CreateSwapChainSurface( *swapChain, *m_Device );
            DESERT_VERIFY( surface.IsSuccess(), "Failed to create the swapchain's surface: {}", surface.GetError() );
            Core::NoteMainThreadBeat();
            std::optional<std::string> swapChainRefusal;
            auto                       buildSwapChain = [&]() noexcept
            {
                if ( const auto built = m_Window->SetupSwapChain( m_Device ); !built.IsSuccess() )
                    swapChainRefusal = built.GetError();
            };
            RunWhileMainThreadAnswers( buildSwapChain, followPhases );
            DESERT_VERIFY( !swapChainRefusal, "Failed to setup SwapChain: {}", swapChainRefusal.value_or( "" ) );

            // 6b. THE LOADING PRESENTER (Core/LoadingPresenter.hpp) exists whenever the swapchain does: from here on
            // a loading screen is presented by its thread, never by a world frame.
            auto presenter = Core::CreateLoadingPresenter( m_Device, swapChain );
            DESERT_VERIFY( presenter.IsSuccess(), "Failed to create the loading presenter: {}", presenter.GetError() );
            m_LoadingPresenter      = presenter.ExtractValue();
            m_OuterLoadingPresenter = std::exchange( t_LoadingPresenter, m_LoadingPresenter.get() );
        }
        // 6c. THE COVER HANDS THE SCREEN TO THE PRESENTER (LOADING-GAP-3 D6; UE: the MoviePlayer takes over from the
        // splash). The presenter is given what the cover shows and held; the cover keeps painting until the
        // presenter presents, then is released: the screen is never unpainted, and the frame loop skips frames
        // (LoadingHoldMode::SkipFrames, Run's step 1a) until a layer holds it for world frames or releases it.
        if ( m_BootCover && m_BootCover->IsHeld() )
            HandCoverToPresenter();
        Core::NoteMainThreadBeat();
        Core::SetMainThreadStep( bootPhases[followedPhase].Label );
        const Core::ScopedWorkItem rendererItem( startupSink, "renderer" );

        // 7. Initialize Global Renderer - off the main thread again (the BRDF LUT, the fallback textures),
        // its two refusals carried back as values and refused here as before.
        //
        // ITS RESULT WAS DISCARDED. Renderer::Init returns BoolResultStr and can fail for two reasons that
        // matter — no rendering API was selected, and the BRDF LUT could not be created — after either of
        // which every frame below is drawn against half a renderer. Same instrument as the swapchain line
        // above it, and for the same reason: there is no partially-working renderer to continue with.
        //
        // Init order: every REFLECT()-annotated type is already registered (the executable's Reflection.gen.cpp
        // runs the module list at static initialisation, BINT-ENG); the engine's renderer client is attached;
        // then the renderer starts (API, BRDF LUT).
        LOG_INFO( "[Reflection] {} reflected type(s) registered",
                  Reflection::ReflectionRegistry::Get().All().size() );
        std::optional<std::string> clientRefusal;
        std::optional<std::string> rendererRefusal;
        auto                       startRenderer = [&]() noexcept
        {
            const auto clientAttached =
                 Graphic::Renderer::GetInstance().AttachClient( std::make_unique<EngineRendererClient>() );
            if ( !clientAttached.IsSuccess() )
            {
                clientRefusal = clientAttached.GetError();
                return;
            }
            const auto rendererReady = Graphic::Renderer::GetInstance().Init();
            if ( !rendererReady.IsSuccess() )
                rendererRefusal = rendererReady.GetError();
        };
        RunWhileMainThreadAnswers( startRenderer, followPhases );
        DESERT_VERIFY( !clientRefusal, "Failed to attach the renderer client: {}", clientRefusal.value_or( "" ) );
        DESERT_VERIFY( !rendererRefusal, "Failed to initialize the renderer: {}", rendererRefusal.value_or( "" ) );

        // A DEVICE CAN BE LOST BEFORE THE FIRST FRAME. Everything above uploads to the GPU — the BRDF LUT,
        // the fallback textures, the swapchain's images — and on this machine another process's GPU reset
        // is as likely during startup as at any other moment. Without this the engine would enter Run()
        // with a latched device and half-built resources, and the loop's own check would only stop it one
        // frame later, after a stream of refusals. Refusing HERE names the cause while it is still the
        // only thing that has gone wrong.
        DESERT_VERIFY( !Graphic::DeviceLost::IsLost(),
                       "The GPU device was lost while the engine was starting up; see the [DeviceLost] "
                       "block above. Nothing was drawn and nothing was open, so there is nothing to "
                       "recover — start again." );

        m_EngineSubsystems.emplace( *this, m_Events, m_ApplicationEventNode );
    }

    Application::~Application()
    {
        // A refused start built no device and no renderer, so there is nothing below to wait on or release.
        if ( !m_StartupRefusal.empty() )
            return;

        // The loading presenter stops presenting and dies before anything it records with or presents to: the
        // renderer, the device's queues, the window's swapchain (LoadingPresenter.hpp).
        if ( m_LoadingPresenter )
        {
            m_LoadingPresenter->Release();
            t_LoadingPresenter = m_OuterLoadingPresenter;
            m_LoadingPresenter.reset();
        }

        // Nothing below may be recorded into, or referenced by, a command buffer the GPU has not finished
        // with. Run() has already presented its last frame, but presentation only queues the work.
        if ( m_Device )
            m_Device->WaitIdle();

        m_EngineSubsystems.reset();

        // The render caches the worlds parked as their components died (FrameManager::RetireAfterFrames) are
        // released while the device that owns them is alive: the queue is a static and would outlive it.
        FrameManager::GetInstance().ReleaseRetiredNow();

        // Everything the renderer generated at Init() (the BRDF LUT, the fallback textures, the API
        // object) and every GPU resource the registries handed out lives in a static that outlives this
        // object. Released here, while the device and the allocator are still alive, because a static
        // destructor cannot be ordered against them.
        Graphic::Renderer::GetInstance().Shutdown();

        // Members then die window -> device -> context; see the note on the declarations.
    }

    bool Application::OnWindowClosed( Common::EventWindowClose& /*close*/ )
    {
        if ( m_CloseGate.StopsNow() )
            m_IsRunningApplication = false;
        return true;
    }

    void Application::ReportLayerFailure( const char* stage, Common::Layer* layer, const std::string& error )
    {
        // ONCE PER DISTINCT MESSAGE, and the deduplication is the point rather than tidiness. `OnUpdate`
        // and `OnUIRender` run every frame, so a failure that persists — a scene that will not begin,
        // a pipeline that will not build — is not one event but sixty a second. Logging each one makes
        // the log unreadable, which is the same outcome as not logging at all; these four results were
        // dropped on the floor before this commit and the cure must not be a flood.
        const std::string key = std::string( stage ) + '|' + layer->GetName() + '|' + error;
        if ( !m_ReportedLayerFailures.insert( key ).second )
            return;

        LOG_ERROR( "[Application] layer '{}' failed in {}: {}", layer->GetName(), stage, error );
    }

    void Application::AttachLayer( std::unique_ptr<Common::Layer> layer )
    {
        // Borrowed back out of the stack, which now owns it: attaching must not need a second claim.
        Common::Layer* pushed = m_LayerStack.PushLayer( std::move( layer ) );
        if ( !pushed )
            return;

        const auto attached = pushed->OnAttach();
        if ( !attached.IsSuccess() )
        {
            // A layer that did not attach has no resources, and the loop below is about to call OnUpdate
            // on it sixty times a second. Refusing to start is the only answer that does not turn a
            // startup failure into a stream of consequences with a nonzero exit code nowhere in sight —
            // Close's own comment already says why exit 0 on a failed run is the worse error.
            LOG_ERROR( "[Application] layer '{}' failed to attach: {}", pushed->GetName(), attached.GetError() );
            Close( 1 );
        }
    }

    bool Application::EndRunOnDeviceLoss( const char* stage )
    {
        if ( !Graphic::DeviceLost::IsLost() )
            return false;

        // The explanation was already printed, once, by whoever first met the loss. This line only says
        // which stage of the loop is standing down, so that the log reads as one event with an ending
        // rather than as a second, unrelated failure.
        LOG_ERROR( "[Application] the device is lost; ending the run while {}. The [DeviceLost] block "
                   "above is the cause, and the {} Vulkan calls refused since then are what did NOT go to "
                   "a dead device.",
                   stage, Graphic::DeviceLost::RefusedCalls() );
        Close( kExitDeviceLost );
        return true;
    }

    void Application::Run()
    {
        float m_LastFrameTime = 0.0f;
        // Loop state rather than a member: nothing outside this loop has a use for it, and the whole of
        // what it remembers is whether the PREVIOUS iteration stood down (see 1b below).
        Graphic::DrawableAreaGate drawableArea;
        // The '[Threads]' census is written once, after the first frame: the render, submit and pool threads run.
        bool threadsCensused = false;
        // A shared view resource forgotten by the game thread while a view records on the render task waits for
        // it (ViewResourceRegistry::SetForgetFence).
        Graphic::ViewResourceRegistry::SetForgetFence( [] { ::Desert::Engine::RenderTask::Get().JoinOnGameThread(); } );
        // THE SCENE VIEWS RECORD ON THE RENDER TASK, overlapping the interface (UE: the rendering thread records
        // the view family while the game thread ticks and paints Slate). What the views read from the world is
        // gathered on this thread first (ExtensionPass::Gather, BeginScene's snapshots); the palette's
        // "Debug.Scene record: serial" puts them back inline for a frame compare.
        RenderTask::Get().SetOverlapped( true );
        // A failure of the frame's render-task half (its begin, its submit and present), handed back to this loop
        // (OVERLAP-ON-1): the job notes it, the loop acts on it at the next check, as it acted on the result.
        struct RenderFailure
        {
            std::mutex  Mutex;
            bool        Failed  = false;
            bool        EndsRun = false;
            std::string Stage;
            std::string Error;
        };
        RenderFailure renderFailure;
        const auto    noteFailure =
             [&renderFailure]( const char* stage, const bool endsRun, const std::string& error )
        {
            const std::lock_guard<std::mutex> lock( renderFailure.Mutex );
            if ( renderFailure.Failed )
                return;
            renderFailure.Failed  = true;
            renderFailure.EndsRun = endsRun;
            renderFailure.Stage   = stage;
            renderFailure.Error   = error;
        };
        // True: the run ends (the caller breaks).
        const auto endRunOnRenderFailure = [this, &renderFailure]() -> bool
        {
            std::string stage;
            std::string error;
            bool        endsRun = false;
            {
                const std::lock_guard<std::mutex> lock( renderFailure.Mutex );
                if ( !renderFailure.Failed )
                    return false;
                renderFailure.Failed = false;
                stage                = renderFailure.Stage;
                error                = renderFailure.Error;
                endsRun              = renderFailure.EndsRun;
            }
            if ( EndRunOnDeviceLoss( stage.c_str() ) )
                return true;
            LOG_ERROR( "[Application] {} failed: {}", stage, error );
            if ( !endsRun )
                return false;
            Close( 1 );
            return true;
        };
        // The presented notifications each layer captured before step 6 (CaptureFramePresented), queued at step 7
        // and delivered once their frame is out. Each stamped with its frame (GetGameFrameCount before step 6
        // moves it): with GameRenderPipelining on, step 4b may find frame N-1 still presenting, and only the
        // frames before RenderTask::SyncPreviousFrame's answer are out.
        struct PresentedNotification
        {
            uint64_t              Frame = 0;
            std::function<void()> Notify;
        };
        std::vector<PresentedNotification> presentedPending;
        // @p doneBefore: every frame before it is out (UINT64_MAX after a Join: all of them). In frame order.
        const auto deliverPresented = [&presentedPending]( const uint64_t doneBefore = UINT64_MAX )
        {
            std::vector<std::function<void()>> due;
            const auto firstPending = std::find_if( presentedPending.begin(), presentedPending.end(),
                                                    [doneBefore]( const PresentedNotification& pending )
                                                    { return pending.Frame >= doneBefore; } );
            for ( auto it = presentedPending.begin(); it != firstPending; ++it )
                due.push_back( std::move( it->Notify ) );
            presentedPending.erase( presentedPending.begin(), firstPending );
            // A lost device is asked for no screenshot (the run ends at the failure check).
            if ( Graphic::DeviceLost::IsLost() )
                return;
            for ( const std::function<void()>& notify : due )
                notify();
        };
        while ( m_IsRunningApplication )
        {
            // THE SLOW-FRAME SPLIT: a stamp at the top of the iteration, one at the start of steps 3, 4, 4b, 5, 6, 7
            // and 8, and one at the end of step 8; the parts sum to the frame. A frame over kSlowFrameMs says where its
            // time went in one '[Frame]' line after step 8 (a log only, nothing is gated by it). 'prepare' is the
            // iteration's head through step 2 (on the frame the presenter stops skipping frames, its last tick); 'frame-wait' is
            // step 3, the GPU fence and the render task's earlier frames; 'sync' is step 4b, frame N-1's render work.
            const auto stepPrepare = std::chrono::steady_clock::now();

            // Frame boundary for the profiler (publishes last frame, flips Optick's frame). Placed at the
            // very top so every scope below — acquire, update, UI, present — is attributed to this frame.
            DESERT_PROFILE_FRAME( "Frame" );

            float    time     = (float)glfwGetTime();
            const float held     = std::exchange( m_ExcludedSeconds, 0.0f );
            const float timestep = m_FixedDeltaTime.has_value() ? *m_FixedDeltaTime
                                                                : std::max( 0.0f, time - m_LastFrameTime - held );
            m_LastFrameTime   = time;

            {
                DESERT_PROFILE_SCOPE( "EngineStats" );
                m_EngineStats.Update();
            }

            // 1. Pump GLFW events before touching any GPU resources.
            // Resize/close callbacks can destroy descriptor sets and framebuffers; they must
            // fire outside of a recording session, before PrepareNextFrame applies a requested rebuild.
            {
                DESERT_PROFILE_SCOPE( "ProcessEvents" );
                m_Window->ProcessEvents();
            }

            // 1a. THE LOADING PRESENTER HOLDS THE SCREEN AND NO FRAME RUNS (LoadingHoldMode::SkipFrames: the boot from
            // the cover's hand-off on; Core/LoadingPresenter.hpp). The presenter presents the loading screen on its
            // own thread; the layers advance their start in OnCoverTick instead of a frame, and the one that can run
            // world frames holds the presenter for them (WorldFrames) or releases it there - this iteration then runs
            // a whole frame. Still skipping: the loop waits out the rest of the presenter's period, BEFORE ANY FRAME
            // IS BEGUN (the drawable-area skip below says why that makes `continue` safe). A tick whose slices took
            // longer than the period does not wait at all.
            const auto presenterSkipsFrames = [this]
            {
                return m_LoadingPresenter && m_LoadingPresenter->IsHeld() &&
                       m_LoadingPresenter->Mode() == Core::LoadingHoldMode::SkipFrames;
            };
            if ( presenterSkipsFrames() )
            {
                const auto tickStart = std::chrono::steady_clock::now();
                for ( const auto& layer : m_LayerStack )
                {
                    DESERT_PROFILE_SCOPE( "Layers: OnCoverTick" );
                    layer->OnCoverTick();
                }
                if ( presenterSkipsFrames() )
                {
                    std::this_thread::sleep_until(
                         tickStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                          std::chrono::duration<double, std::milli>( Core::kLoadingPresentPeriodMs ) ) );
                    continue;
                }
            }

            // 1b. STAND THE WHOLE FRAME DOWN WHILE THERE IS NOTHING TO DRAW INTO.
            //
            // A minimised window reports a 0x0 framebuffer, and no image can be acquired from a surface
            // with no area. Everything below then runs on a frame that cannot finish: the acquire fails,
            // Submit still waits on the PresentComplete semaphore that acquire never signalled
            // (VUID-vkQueueSubmit-pWaitSemaphores-03238) and Present hands back whatever image index was
            // left from the last real frame. Measured on Windows, three minimise/restore cycles: 72
            // acquire failures and 72 of that VUID, one pair per frame.
            //
            // HERE, BEFORE THE FRAME IS BEGUN, WHICH IS WHAT MAKES `continue` SAFE. Skipping the rest of the
            // loop after BeginFrame would leave a frame open, and skipping it after the late acquire (step 5,
            // RendererAPI::ImportBackBuffer) would leak an acquired image every iteration until the next
            // acquire blocked forever (see BeginFrame's failure branch below, which cannot use `continue` for
            // exactly that reason). Nothing has been begun or acquired at this point in the loop.
            //
            // The event pump above keeps running, which is what eventually delivers the restore.
            const auto drawable = drawableArea.Observe( m_Window->HasDrawableArea() );
            if ( drawable.SkipFrame )
            {
                if ( drawable.AnnounceStop )
                    LOG_INFO( "[Application] the window has no drawable area (minimised); standing the "
                              "frame loop down until it comes back. Nothing is acquired, recorded, "
                              "submitted or presented until then." );

                // NOT A SPIN. Present is what paced this loop, and skipping it removes the only thing that
                // made an iteration cost anything — a minimised editor would otherwise burn a core doing
                // nothing. Long enough to idle, short enough that the restore is acted on in one frame's
                // worth of time.
                // A frame handed to the render task finishes, and is announced, before the loop stands down.
                RenderTask::Get().Join();
                deliverPresented();
                std::this_thread::sleep_for( std::chrono::milliseconds( 16 ) );
                continue;
            }
            if ( drawable.AnnounceResume )
            {
                LOG_INFO( "[Application] the window has a drawable area again; frames resume." );
            }

            // 2. Prepare Frame: the frame boundary (a requested swapchain rebuild is applied, a lost device is
            // reported). NOT the acquire any more: the swapchain image is acquired late, when the frame's final
            // pass imports the back buffer during step 5 (RendererAPI::ImportBackBuffer, PRESENT-COST), so the
            // CPU no longer blocks on the display (vsync, a full present queue) before it has built the frame.
            {
                DESERT_PROFILE_SCOPE( "PrepareNextFrame (frame boundary)" );
                // ITS RESULT USED TO BE DISCARDED — by this line, and by the two links beneath it, which
                // both declared themselves void over a backend that returns one. A frame that could not
                // acquire an image was therefore recorded and submitted anyway.
                // A REQUESTED SWAPCHAIN REBUILD IS APPLIED HERE, ON THE WINDOW'S THREAD, with nothing on the
                // render task (RendererContext::BeginFrame): it releases the images the frame in flight presents
                // and the capture staging that frame's window shot reads, and on Windows the swapchain's create
                // and destroy talk to the window, whose messages only this thread pumps. So the loop joins, and
                // announces that frame (the serial order), only when a rebuild is pending (OVERLAP-ON-3; UE:
                // RHIResizeViewport runs on the game thread behind FlushRenderingCommands). Every other frame
                // boundary overlaps the frame in flight.
                if ( const std::shared_ptr<Graphic::SwapChain> swapChain = m_Window->GetWindowSwapChain();
                     swapChain && swapChain->RebuildPending() )
                {
                    RenderTask::Get().Join();
                    deliverPresented();
                }
                const auto prepared = m_Window->PrepareNextFrame( *m_RendererContext );
                if ( !prepared.IsSuccess() )
                {
                    if ( EndRunOnDeviceLoss( "preparing the next frame" ) )
                        break;
                    // A failure here that is NOT a device loss has no other cause today — the Vulkan
                    // backend's frame boundary reports only that — so this branch is currently unreachable
                    // and is a log rather than an ending. Reporting it and carrying on is what this line
                    // did before, with the difference that it now says so.
                    LOG_ERROR( "[Application] PrepareNextFrame failed: {}", prepared.GetError() );
                }
            }

            // 2b. RELEASE WHAT NOTHING NEEDS ANY MORE, if a scene change asked for it.
            //
            // HERE AND NOT AT THE SCENE CHANGE ITSELF, for two reasons that are both about what is alive
            // at the moment of the sweep: the scene being replaced is destroyed by the time this frame
            // starts (a sweep during the swap would see its assets as reachable and free nothing), and no
            // command buffer is open yet, so dropping a built material cannot invalidate one that is
            // recording. The material graveyard's own collector runs a few lines later inside the layer
            // update, which is what actually returns the descriptor pools.
            //
            // Free when nothing is due: RunIfDue tests one bool and does not build the root set. A due sweep runs
            // in slices, one per frame within AssetEvictionSettings::SliceBudgetMs, until it is done.
            {
                DESERT_PROFILE_SCOPE( "Assets: Eviction" );
                static const Assets::AssetEvictionSettings kEviction{};
                Assets::AssetEvictionSchedule::RunIfDue( [] { return Core::CollectAssetRootsFromLiveScenes(); },
                                                         kEviction );
            }

            // The meshes and textures a sweep dropped are freed here, frames later, once no frame in flight can
            // still draw them (Assets::FrameRetireQueue). Every frame, because the margin is counted in frames
            // begun.
            {
                DESERT_PROFILE_SCOPE( "Assets: Retire Evicted" );
                Runtime::ResourceRegistry::GetMeshService()->RetireEvicted();
                Runtime::ResourceRegistry::GetTextureService()->RetireEvicted();
            }

            // Textures whose cook finished on a worker get their GPU image here, within the per-frame upload
            // budget (TextureUploadSettings), before any command buffer of this frame is open.
            {
                DESERT_PROFILE_SCOPE( "Textures: Pump Uploads" );
                Runtime::ResourceRegistry::GetTextureService()->PumpUploads();
            }
            {
                DESERT_PROFILE_SCOPE( "Textures: Update Streaming" );
                Runtime::ResourceRegistry::GetTextureService()->UpdateStreaming();
            }

            const auto stepFrameWait = std::chrono::steady_clock::now();
            // 3. Start recording commands for this frame. Its first statement is the frame's one CPU wait on the GPU
            // (row "Wait for GPU": the fence of frame N-k, k = frames in flight, VulkanRendererAPI::BeginFrame), so
            // everything above it in this iteration overlaps the GPU still executing earlier frames.
            // OVERLAP-ON-1: the GPU wait stays here, on the game thread, which writes this slot's per-frame data
            // from now on; the slot's recording begins on the render task (job "Frame: Begin" below), behind frame
            // N-1's submit, so the render graph's frame objects are begun in frame order on the recording thread.
            // The fence of frame N-k is waited only once N-k was submitted: with one frame of lag and k >= 2 it
            // always was (the last iteration's SyncPreviousFrame); a swapchain of one image joins first.
            {
                const FrameManager& frames = FrameManager::GetInstance();
                const uint64_t      frame  = frames.GetGameFrameCount();
                const uint32_t      slots  = frames.GetMaxFramesInFlight();
                // Pipelined (FPS-GAME-RENDER-PIPE), step 4b no longer guarantees N-1 out, so this is the wait that
                // bounds the lead: frame N-k's jobs alone, not the frames after it.
                if ( frame >= slots && !RenderTask::Get().FrameSubmitted( frame - slots ) )
                {
                    if ( RenderTask::Get().GameRenderPipelining() )
                        RenderTask::Get().WaitFrameSubmitted( frame - slots );
                    else
                        RenderTask::Get().Join();
                }
            }
            const auto frameBegun = []
            {
                DESERT_PROFILE_SCOPE( "Renderer: BeginFrame" );
                return Graphic::Renderer::GetInstance().WaitFrameSlot();
            }();
            if ( !frameBegun.IsSuccess() )
            {
                // END THE RUN, and neither of the two cheaper answers is available here.
                //
                // Recording anyway is what this line did before: everything below writes into the command
                // buffer BeginFrame was supposed to open, and with no open buffer PresentFinalImage still
                // submits and presents — a stale or torn image with no error anywhere, which is the
                // failure shape this project has paid for more than once.
                //
                // `continue` is worse still, and less obviously so: it skips the frame's submit, and the
                // frame slot's state (and, if an import ever ran before this, an acquired swapchain image that
                // only a present gives back) would carry into the next iteration unfinished.
                //
                // Both of BeginFrame's failures are terminal anyway — the window is gone, or
                // vkBeginCommandBuffer refused. The SECOND of those used to be described here as "which
                // means the device is lost", and that reading is now a branch of its own rather than a
                // guess: a lost device leaves by the line below with its own exit code, and everything
                // still reaching exit 1 is a failure that really is ours.
                if ( EndRunOnDeviceLoss( "beginning the frame" ) )
                    break;

                LOG_ERROR( "[Application] BeginFrame failed, ending the run: {}", frameBegun.GetError() );
                Close( 1 );
                break;
            }
            {
                const RenderTask::ScopedOwner frameWork( RenderTask::FrameOwner() );
                RenderTask::Get().Enqueue( "Frame: Begin",
                                           [&noteFailure]() -> Common::BoolResultStr
                                           {
                                               DESERT_PROFILE_SCOPE( "Renderer: BeginFrame (recording)" );
                                               Common::BoolResultStr begun =
                                                    Graphic::Renderer::GetInstance().BeginFrameRecording();
                                               if ( !begun.IsSuccess() )
                                                   noteFailure( "beginning the frame", true, begun.GetError() );
                                               return begun;
                                           } );
            }
            if ( endRunOnRenderFailure() )
                break;

            const auto stepUpdate = std::chrono::steady_clock::now();
            // 4. Update layers (Scene rendering to offscreen buffers)
            for ( const auto& layer : m_LayerStack )
            {
                DESERT_PROFILE_SCOPE( "Layers: OnUpdate" );
                const auto updated = layer->OnUpdate( Common::Timestep( timestep ) );
                if ( !updated.IsSuccess() )
                    ReportLayerFailure( "OnUpdate", layer.get(), updated.GetError() );
            }

            const auto stepSync = std::chrono::steady_clock::now();
            // 4b. THE FRAME BOUNDARY (UE FFrameEndSync with one frame of lag, OVERLAP-ON-1). Frame N-1's render
            // work - views, interface, submit and present - has finished before this frame's interface is painted,
            // and N-1 is announced (its presented notifications, then the commands deferred behind it). The head
            // and the tick above overlapped it, and so did the views' game-thread halves: a view's bracket waits
            // for the views in flight only (RenderTask::JoinViews, CPU-GT-OVERLAP), not for N-1's interface draw,
            // submit and present.
            // GameRenderPipelining on (FPS-GAME-RENDER-PIPE; UE: Slate's frame N runs while the rendering thread
            // finishes N-1): only N-2 is waited here, so this frame's interface is painted while N-1's interface
            // draw, submit and present still record (RenderTask::SyncPreviousFrame); the presented notifications
            // of the frames already out are announced, N-1's at the latest at the next boundary.
            const uint64_t framesOutBefore = RenderTask::Get().SyncPreviousFrame();
            deliverPresented( framesOutBefore );
            if ( endRunOnRenderFailure() )
                break;

            const auto stepUi = std::chrono::steady_clock::now();
            // 5. UI Rendering
            {
                DESERT_PROFILE_SCOPE( "UI Render" );
                for ( const auto& layer : m_LayerStack )
                {
                    const auto rendered = layer->OnUIRender();
                    if ( !rendered.IsSuccess() )
                        ReportLayerFailure( "OnUIRender", layer.get(), rendered.GetError() );
                }
                // NOT THE FRAME'S FENCE ANY MORE (OVERLAP-ON-1): the frame's views and interface are jobs, and its
                // submit and present follow them on the same queue (step 6). Deferred events change what those
                // jobs read, so a frame that has some joins its jobs first (today's order); one without any
                // does not.
                if ( m_Events.DeferredCount() > 0 )
                {
                    RenderTask::Get().Join();
                    m_Events.RouteDeferred();
                }
            }

            // Whether this frame is handed to the render task (steps 6 and 7, OVERLAP-ON-1).
            const bool handedOver = RenderTask::Get().Overlaps();
            // The frame this iteration built (step 6 moves the count on): its presented notifications' stamp.
            const uint64_t builtFrame = FrameManager::GetInstance().GetGameFrameCount();
            // Each layer captures what its presented notification needs of THIS frame (the serial that built it,
            // its shot record), BEFORE step 6 enqueues the submit and present, IN BOTH MODES (OVERLAP-ON-5): a job a
            // layer enqueues in its capture runs in this frame's order, after its views and before its submit and
            // present (EditorLayer's "Editor: frame census", "Editor: shot copy" - the shot's image is copied in
            // the frame's own submission, UE FScreenshotRequest).
            std::vector<std::function<void()>> captured;
            {
                DESERT_PROFILE_SCOPE( "CaptureFramePresented" );
                for ( const auto& layer : m_LayerStack )
                    if ( std::function<void()> notify = layer->CaptureFramePresented( handedOver ) )
                        captured.push_back( std::move( notify ) );
            }
            const auto stepPresent = std::chrono::steady_clock::now();
            // 6. Submit all recorded commands and Present. No fence wait here (GPU-COST-11): the only block left in
            // this row is vkQueuePresentKHR's own ("Vulkan: Present", a full presentation queue under FIFO vsync);
            // the GPU throttle is step 3's "Wait for GPU".
            {
                DESERT_PROFILE_SCOPE( "PresentFinalImage (Submit)" );
                // The frame's LAST job (RenderTask::ThreadMain names a job of this frame that starts after it):
                // the render task submits and presents frame N while this thread goes on to frame N+1's head
                // and tick
                // (UE: the render thread presents, the game thread waits only for N-1). Inline in serial mode and
                // with the overlap off, where Renderer::PresentFinalImage moves the frame count itself. A lost
                // device is noticed here inline, else at step 4b; either way before the frame is announced.
                {
                    const RenderTask::ScopedOwner frameWork( RenderTask::FrameOwner() );
                    RenderTask::Get().Enqueue( "Frame: Submit/Present",
                                               [this, &noteFailure]() -> Common::BoolResultStr
                                               {
                                                   Common::BoolResultStr sent = m_Window->PresentFinalImage();
                                                   if ( !sent.IsSuccess() )
                                                       noteFailure( "submitting and presenting the frame", false,
                                                                    sent.GetError() );
                                                   return sent;
                                               } );
                }
                if ( handedOver )
                    FrameManager::GetInstance().NextFrame();
                // Inline the result is here already; handed over, at the next check (step 4b).
                if ( endRunOnRenderFailure() )
                    break;
            }

            const auto stepPresented = std::chrono::steady_clock::now();
            // 7. The frame's announcement. Nothing is read back here: a picture of the frame was copied in its own
            // submission by a job its layer captured before step 6. A layer that must not answer a question before
            // a frame has answered it gets its instant once the frame is out - now inline, else at step 4b.
            {
                DESERT_PROFILE_SCOPE( "OnFramePresented" );
                // The notifications captured before step 6 run once the frame is out: now when it was presented
                // inline, else at the next iteration's frame boundary (step 4b), behind its submit and present. A
                // run that ended at step 6 announces nothing of this frame, as before.
                for ( std::function<void()>& notify : captured )
                    presentedPending.push_back( PresentedNotification{ builtFrame, std::move( notify ) } );
                if ( !handedOver )
                    deliverPresented();
            }

            const auto stepPersist = std::chrono::steady_clock::now();
            // 8. Pipelines the driver built this frame go to disk now rather than only at a clean exit.
            {
                DESERT_PROFILE_SCOPE( "PersistPipelineCache" );
                if ( const auto persisted = m_Device->PersistPipelineCache(); !persisted )
                    LOG_WARN( "[PipelineCache] not written: {}", persisted.GetError() );
            }

            {
                const auto stepEnd = std::chrono::steady_clock::now();
                const auto ms      = []( const std::chrono::steady_clock::time_point from,
                                         const std::chrono::steady_clock::time_point to )
                { return std::chrono::duration<double, std::milli>( to - from ).count(); };
                if ( const double frameMs = ms( stepPrepare, stepEnd ); frameMs > kSlowFrameMs )
                    LOG_INFO( "[Frame] {:.1f} ms step '{}' prepare {:.1f} frame-wait {:.1f} update {:.1f} sync {:.1f} "
                              "ui {:.1f} present {:.1f} presented {:.1f} persist {:.1f}",
                              frameMs, Core::MainThreadStep(), ms( stepPrepare, stepFrameWait ),
                              ms( stepFrameWait, stepUpdate ), ms( stepUpdate, stepSync ), ms( stepSync, stepUi ),
                              ms( stepUi, stepPresent ), ms( stepPresent, stepPresented ), ms( stepPresented, stepPersist ),
                              ms( stepPersist, stepEnd ) );
            }

            if ( !threadsCensused )
            {
                threadsCensused = true;
                LOG_INFO( "[Threads] {}", Common::DescribeEngineThreads() );
            }

            // 9. The frame rate limit (GameUserSettings::Display.FrameRateLimit): the next frame starts on
            // the pacer's schedule. Returns at once when there is no limit.
            {
                DESERT_PROFILE_WAIT( "FramePacer" );
                m_FramePacer.WaitForNextFrame();
            }
        }

        // The last frame handed over is out and announced before the render task's thread ends with the loop,
        // and that before the layers release what its jobs recorded with.
        RenderTask::Get().Join();
        deliverPresented();
        RenderTask::Get().Shutdown();
        Graphic::ViewResourceRegistry::SetForgetFence( nullptr );

        // Window closed: detach layers (top-down) so each releases its resources and clears its
        // session state — e.g. EditorLayer::OnDetach removes the crash-recovery lock. Nothing else
        // calls OnDetach (the LayerStack dtor is empty), so without this a normal quit looked like
        // an unclean exit and the recovery prompt reappeared on every launch.
        for ( auto it = m_LayerStack.end(); it != m_LayerStack.begin(); )
        {
            Common::Layer* layer    = ( *--it ).get();
            const auto     detached = layer->OnDetach();
            if ( !detached.IsSuccess() )
                ReportLayerFailure( "OnDetach", layer, detached.GetError() );
        }
    }

    void Application::Init()
    {
    }

    void Application::Destroy()
    {
    }

    void Application::HandCoverToPresenter()
    {
        Core::SetMainThreadStep( "loading presenter" );
        const auto start   = std::chrono::steady_clock::now();
        const auto elapsed = [start]
        { return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count(); };
        // The cover keeps the screen while the hand-off waits: it paints what is due and answers the OS.
        const auto coverPaints = [this]
        {
            Core::KeepMainThreadAlive();
            m_BootCover->PaintDue();
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        };

        // 1. THE PICTURE FIRST. The boot compose (StartBootPicture) may still run on its worker - a fast warm start
        // reaches the swapchain before the art is decoded - and Release drops a compose in flight, so the presenter
        // is held only once the cover has the authored picture to give it (PaintDue adopts a finished compose and
        // a layer's SetPicture). Without one within the bound the refusal is said and the presenter is held bare.
        std::shared_ptr<const UI::LoadingScreenPicture> picture = m_BootCover->Picture();
        while ( !picture && elapsed() < kHandOffBoundMs )
        {
            coverPaints();
            picture = m_BootCover->Picture();
        }
        // The accent first: the presenter draws the bar fill and the spinner over the picture in it.
        if ( const std::optional<glm::vec4> accent = m_BootCover->Accent() )
            m_LoadingPresenter->SetAccent( *accent );
        if ( picture )
            m_LoadingPresenter->SetPicture( std::move( picture ) );
        else
            LOG_ERROR( "[BootCover] the boot picture was not composed within {:.0f} ms of the swapchain; the loading "
                       "presenter is held without the authored screen until a layer gives it one",
                       kHandOffBoundMs );
        m_LoadingPresenter->SetProgress( m_BootCover->Progress(), m_BootCover->Stage() );
        m_LoadingPresenter->ResetGap();
        m_LoadingPresenter->Hold( Core::LoadingHoldMode::SkipFrames );

        // 2. PRESENTING = A GAP WAS MEASURED: LongestPresentGapMs is the longest interval between two completed
        // presents, above zero once the presenter's presents reach the screen. Until then the cover paints.
        const auto heldAt = std::chrono::steady_clock::now();
        const auto sinceHold = [heldAt]
        { return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - heldAt ).count(); };
        while ( m_LoadingPresenter->LongestPresentGapMs() <= 0.0 && sinceHold() < kHandOffBoundMs )
            coverPaints();
        if ( m_LoadingPresenter->LongestPresentGapMs() <= 0.0 )
            LOG_ERROR( "[BootCover] the loading presenter has not presented within {:.0f} ms of its hold; the cover "
                       "is released anyway and the screen shows what the swapchain presents",
                       kHandOffBoundMs );
        m_BootCover->Release();
        m_BootCover->NoteHandOffPresent();
    }

    Common::BoolResultStr PresentInterimFrame( const Window& window )
    {
        DESERT_PROFILE_SCOPE( "PresentInterimFrame" );
        if ( const auto presented = window.PresentFinalImage(); !presented.IsSuccess() )
            return Common::MakeError( std::format( "presenting the interim frame: {}", presented.GetError() ) );
        if ( const auto prepared = window.PrepareNextFrame( *EngineContext::GetInstance().GetRendererContext() );
             !prepared.IsSuccess() )
            return Common::MakeError(
                 std::format( "the frame boundary after the interim frame: {}", prepared.GetError() ) );
        if ( const auto begun = Graphic::Renderer::GetInstance().BeginFrame(); !begun.IsSuccess() )
            return Common::MakeError( std::format( "beginning after the interim frame: {}", begun.GetError() ) );
        return BOOLSUCCESS;
    }

} // namespace Desert::Engine

namespace Desert::Core
{
    LoadingPresenter* ApplicationLoadingPresenter()
    {
        return Engine::t_LoadingPresenter;
    }
} // namespace Desert::Core
