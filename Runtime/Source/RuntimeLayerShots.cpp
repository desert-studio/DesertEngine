// RuntimeLayer's scripted shots, boot report and measured travel (the dev-instrument half of the layer),
// split from RuntimeLayer.cpp so each file holds one responsibility.
#include <Engine/UI/Ecs/UIWindowClipboard.hpp>
#include <Engine/Core/PlayerStart.hpp>
#include "RuntimeLayer.hpp"

#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/AssetServiceRegistration.hpp>
#include "RuntimeShot.hpp"
#include "QualityMenu.hpp"
#include <Audio/AudioEngine.hpp>
#include <Engine/Core/LoadingMovie.hpp>
#include <Projects/GameSettings.hpp>
#include <Projects/RendererSettings.hpp>

#include <Engine/Assets/ContentRegistry.hpp>

#include <Common/Core/AssetPathIndex.hpp>
#include <Common/Utilities/ContentScanLedger.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Assets/SyncLoadLedger.hpp>

#include <Engine/Core/Scene.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Engine/Core/LevelTravel.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/Window.hpp>
#include <Engine/Core/Serialize/SceneSerializer.hpp>
#include <Engine/Core/Serialize/SceneFormat.hpp>
#include <Engine/Core/Serialize/ExternalEntities.hpp>
#include <Projects/ProjectContext.hpp>
#include <Engine/Graphic/QualityBoot.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/DisplayOutput.hpp>

#include <Common/Settings/MachineSettings.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/BootContent.hpp>
#include <Engine/Audio/SoundClassRegistry.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/ContentWork.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Engine/Core/WorldSystems.hpp>
#include <Engine/ECS/System/ScriptSystem.hpp>
#include <UI/UIWorld.hpp>
#include <Engine/UI/Ecs/UICanvasRendererEcs.hpp>

// STB_IMAGE_WRITE_IMPLEMENTATION is already compiled into Desert.lib (stb_image.obj); declare only.
// Only the development tools write a PNG from this host (--shot, --render-movie), so a shipping build
// does not need the declaration either.
#if DESERT_DEV_INSTRUMENTS
#include <stb_image/stb_image_write.h>
#include <Engine/Core/Glfw.hpp>
#include <rflcpp/rfl/enums.hpp>
#endif

#include <Common/Utilities/FileSystem.hpp>
#include <Common/Core/Logger.hpp>

#include <Engine/Graphic/Texture.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/SwapChain.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/Framebuffer.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Render2DCore/DrawList2D.hpp>
#include <Engine/Graphic/Render2D/Render2D.hpp>
#include <Engine/Graphic/Render2D/UIRenderTextureCache.hpp>
#include <Engine/Graphic/Materials/MaterialExecutor.hpp>
#include <Engine/Graphic/Materials/Properties/Texture2DProperty.hpp>
#include <Engine/UI/Ecs/UICanvasLayoutEcs.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Core/Input.hpp>

#include <Common/Core/Events/MouseEvents.hpp>
#include <Common/Core/Events/KeyEvents.hpp>
#include <Common/Core/KeyCodes.hpp>

#include <Engine/UI/Ecs/LoadingOverlay.hpp>
#include <Engine/Assets/ShaderBoot.hpp>
#include <Engine/Core/BootReport.hpp>
#include <Engine/Graphic/PipelineBuilds.hpp>
#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Core/BootSequence.hpp>
#include <Engine/Core/BootCover.hpp>
#include <Engine/Core/LoadingPresenter.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Core/SceneLoadingScreenRead.hpp>
#include <Common/Json/Document.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/JobSystem.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string_view>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Runtime/Services/IVideoService.hpp>

namespace Desert::Player
{
#if DESERT_DEV_INSTRUMENTS
    namespace
    {
        // A shot's folder exists before anything writes into it.
        [[nodiscard]] Common::BoolResultStr MakeShotFolder( const std::filesystem::path& file )
        {
            if ( !file.has_parent_path() || file.parent_path().empty() )
                return BOOLSUCCESS;
            std::error_code ec;
            std::filesystem::create_directories( file.parent_path(), ec );
            if ( ec && !std::filesystem::exists( file.parent_path() ) )
                return Common::MakeFormattedError<bool>( "could not create '{}': {}", file.parent_path().string(),
                                                         ec.message() );
            return BOOLSUCCESS;
        }

        // How long a run's end waits for the presenter's capture in flight: one present, its read-back and the PNG
        // write of a 4K frame fit in it many times; past it the capture is lost and the run fails, saying so.
        constexpr std::chrono::milliseconds kLoadingCaptureWait{ 10000 };
    } // namespace

    void RuntimeLayer::AdvanceShotClock()
    {
        if ( m_ShotSettledAt )
            return;
        using Graphic::PipelineRole;
        const auto&    builds  = Graphic::PipelineBuilds::Get();
        const uint64_t started = builds.Started( PipelineRole::Engine ) + builds.Started( PipelineRole::Material );
        const size_t   pending = builds.Pending( PipelineRole::Engine ) + builds.Pending( PipelineRole::Material );
        const bool     settled = pending == 0 && started == m_ShotCompilesStarted && m_GameFrames > 1;
        m_ShotCompilesStarted  = started;
        if ( !settled )
            return;
        // This game frame is shot frame 1.
        m_ShotSettledAt = m_GameFrames - 1;
        LOG_INFO(
             "[Shot] the world settled at game frame {} ({} pipeline compiles done): shot frames count from it",
             m_GameFrames, started );
    }

    void RuntimeLayer::RecordShotIfDue()
    {
        const auto& shot = RuntimeShot::Get();
        // THE GAME'S SHOT (--shot): counted in GAME frames from 1 (m_GameFrames already counts this one), so a
        // slower boot photographs the same moment of play rather than a loading screen.
        // A SERIES (--shot-count) records its next frame on each following game frame.
        const bool gameDue = shot.Active() && !m_ShotPending && m_ShotNext < shot.Count && m_FrameShowsGame &&
                             ShotClockRuns() && ShotFrames() == shot.Frames + m_ShotNext;
        // THE MEASURED TRAVEL'S GAME FRAME (--travel): the travelled level's first.
        const bool travelDue = m_TravelArrived && m_TravelShot == BootShotState::Waiting && m_FrameShowsGame;
        if ( !gameDue && !travelDue )
            return;
        // Decided either way: OnFramePresented collects it, and a capture that was refused fails the collect.
        if ( gameDue )
            m_ShotPending = true;
        else
            m_TravelShot = BootShotState::Recorded;

        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
        {
            LOG_ERROR( "[Shot] there is no swapchain to capture the presented frame from." );
            return;
        }
        if ( const auto recorded = swapChain->RecordFrameCapture(); !recorded )
            LOG_ERROR( "[Shot] {}", recorded.GetError() );
    }

    Common::BoolResultStr RuntimeLayer::ApplyShotAntiAliasing() const
    {
        const std::string& name = RuntimeShot::Get().AntiAliasing;
        if ( name.empty() )
            return BOOLSUCCESS;
        namespace SC = Common::Scalability;
        // The device's own list, as the quality menu offers it: a method this machine does not run is refused with
        // the names it does, never replaced by another.
        std::string offered;
        for ( const SC::AntiAliasingMethod method : SC::QualityState::Catalog().AntiAliasingMethods )
        {
            const std::string methodName = rfl::enum_to_string( method );
            if ( methodName != name )
            {
                offered += offered.empty() ? "" : ", ";
                offered += methodName;
                continue;
            }
            const auto report = SC::QualityState::SetOverride(
                 SC::Parameter::AntiAliasingMethod, static_cast<SC::ParameterValue>( method ) );
            if ( !report.Refused.empty() )
                return Common::MakeFormattedError<bool>( "--shot-aa {}: {}", name, report.Refused );
            LOG_INFO( "[Shot] anti-aliasing method {} for this run (QualityState override, not saved)", name );
            return BOOLSUCCESS;
        }
        return Common::MakeFormattedError<bool>( "--shot-aa '{}' is not a method this device offers; it offers: {}",
                                                 name, offered );
    }

    void RuntimeLayer::SendHeldKey( const bool pressed )
    {
        // The window's installed callback, read the way GLFW allows (set returns the previous one, put back at
        // once): the press then takes the route of a real key, the window's event routing to OnKeyPressed.
        static_assert( GLFW_KEY_A == 'A' && GLFW_KEY_Z == 'Z' && GLFW_KEY_0 == '0' && GLFW_KEY_9 == '9',
                       "RuntimeShot::HoldKey is the key's ASCII code, which GLFW uses as the key code" );
        m_HoldPressed      = pressed;
        auto* const window = static_cast<GLFWwindow*>( EngineContext::GetInstance().GetNativeWindowHandle() );
        if ( window == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-hold: there is no window to press the key in" );
            m_ShotExitCode = 1;
            return;
        }
        const GLFWkeyfun callback = glfwSetKeyCallback( window, nullptr );
        glfwSetKeyCallback( window, callback );
        if ( callback == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-hold: the window has no key callback to press the key through" );
            m_ShotExitCode = 1;
            return;
        }
        const int key = static_cast<int>( RuntimeShot::Get().HoldKey );
        callback( window, key, glfwGetKeyScancode( key ), pressed ? GLFW_PRESS : GLFW_RELEASE, 0 );
        LOG_INFO( "[Shot] --shot-hold: key {} {} at game frame {}", RuntimeShot::Get().HoldKey,
                  pressed ? "pressed" : "released", m_GameFrames + ( pressed ? 1u : 0u ) );
    }

    void RuntimeLayer::SendSway()
    {
        // The window's installed cursor callback, read as SendHeldKey reads the key one: the move takes the route
        // of a real mouse into Mouse::OnCursorPos, whose delta feeds the look action.
        auto* const window = static_cast<GLFWwindow*>( EngineContext::GetInstance().GetNativeWindowHandle() );
        const GLFWcursorposfun callback = window != nullptr ? glfwSetCursorPosCallback( window, nullptr ) : nullptr;
        if ( window != nullptr )
            glfwSetCursorPosCallback( window, callback );
        if ( callback == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-sway: the window has no cursor callback to move the mouse through" );
            m_ShotExitCode = 1;
            return;
        }
        const auto& shot = RuntimeShot::Get();
        const bool  up   = ( m_SwayFrames / shot.SwayPeriod ) % 2 == 0;
        m_SwayY += up ? -shot.SwayPixels : shot.SwayPixels;
        ++m_SwayFrames;
        callback( window, 0.0, m_SwayY );
        if ( m_SwayFrames == 1 )
            LOG_INFO( "[Shot] --shot-sway: {} px a frame, {} frames each way, from game frame {}", shot.SwayPixels,
                      shot.SwayPeriod, m_GameFrames + 1 );
    }

    void RuntimeLayer::RequestLoadingShotIfDue()
    {
        // THE LOADING SCREEN IS THE PRESENTER'S: its shot is the presenter's next present, read back and written
        // on a worker; one capture at a time. While the startup movie plays, asked once its first picture was
        // presented (the next present is a movie frame); else two present periods after the screen's first
        // picture was handed over, so the present it reads carries that picture and not the one before it.
        if ( m_Presenter->CapturePending() )
            return;
        const bool screenUp =
            m_StartupMovie != nullptr
                ? m_StartupMovie->FirstPresentedAt() != Core::StartupClock::time_point{}
                : m_PictureTaken && MsSince( m_PictureHandedAt ) >= 2.0 * Core::kLoadingPresentPeriodMs;
        if ( !screenUp )
            return;
        const auto& shot = RuntimeShot::Get();
        // --boot-shot: the boot's authored screen. --travel: the travel's first loading screen.
        const bool bootDue   = !shot.BootShot.empty() && m_BootShot == BootShotState::Waiting;
        const bool travelDue = !bootDue && m_TravelStart.has_value() && m_SceneSwitch &&
                               m_TravelLoadingShot == BootShotState::Waiting;
        if ( !bootDue && !travelDue )
            return;
        BootShotState&                                state = bootDue ? m_BootShot : m_TravelLoadingShot;
        std::shared_ptr<const Common::BoolResultStr>& write = bootDue ? m_BootShotWrite : m_TravelLoadingShotWrite;
        const std::filesystem::path                   file( bootDue ? shot.BootShot : m_Travel.LoadingShot() );
        state = BootShotState::Recorded;
        if ( const auto folder = MakeShotFolder( file ); !folder )
        {
            LOG_ERROR( "[Shot] the loading screen: {}", folder.GetError() );
            state          = BootShotState::Collected;
            m_ShotExitCode = 1;
            return;
        }
        write = m_Presenter->CaptureNextPresent( file );
        if ( !write )
        {
            LOG_ERROR( "[Shot] the loading presenter refused the capture of '{}'", file.string() );
            state          = BootShotState::Collected;
            m_ShotExitCode = 1;
        }
    }

    void RuntimeLayer::CollectLoadingShots()
    {
        if ( m_Presenter->CapturePending() )
            return; // the one capture in flight is not written yet
        const auto collect = [this]( BootShotState& state, std::shared_ptr<const Common::BoolResultStr>& write,
                                     const std::string_view what )
        {
            if ( state != BootShotState::Recorded )
                return;
            state = BootShotState::Collected;
            if ( !write || !*write )
            {
                LOG_ERROR( "[Shot] {}: {}", what,
                           write ? write->GetError() : std::string( "no capture was taken" ) );
                m_ShotExitCode = 1;
            }
            else
                LOG_INFO( "[Shot] {} written by the loading presenter", what );
            write.reset();
        };
        collect( m_BootShot, m_BootShotWrite, "the loading screen" );
        collect( m_TravelLoadingShot, m_TravelLoadingShotWrite, "the travel's loading screen" );
    }

    bool RuntimeLayer::WaitLoadingCapture()
    {
        const auto until = std::chrono::steady_clock::now() + kLoadingCaptureWait;
        while ( m_Presenter->CapturePending() )
        {
            if ( std::chrono::steady_clock::now() >= until )
                return false;
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        return true;
    }

    void RuntimeLayer::EndShotSeries()
    {
        if ( m_ShotExitCode == 0 && m_Travel.Active() )
        {
            BeginMeasuredTravel(); // the run now ends on the travelled level's frame; the shot's PNG writes meanwhile
            return;
        }
        FinishShotsAndClose();
    }

    void RuntimeLayer::FinishShotsAndClose()
    {
        // THE RUN ENDS ONCE EVERY SHOT IS ON DISK: the posted PNG writes, then the presenter's capture in flight.
        for ( std::future<Common::BoolResultStr>& write : m_ShotWrites )
            if ( const auto written = write.get(); !written )
            {
                LOG_ERROR( "[Shot] {}", written.GetError() );
                m_ShotExitCode = 1;
            }
        m_ShotWrites.clear();
        if ( !WaitLoadingCapture() )
        {
            LOG_ERROR( "[Shot] the loading presenter's capture was not written within {} ms",
                       kLoadingCaptureWait.count() );
            m_ShotExitCode = 1;
        }
        else
            CollectLoadingShots();
        m_Application->Close( m_ShotExitCode );
    }

    Common::BoolResultStr RuntimeLayer::WriteCapturedFrame( const std::string& file )
    {
        // The read-back (the device idle, the copy out of the staging buffer) is the measuring tool's time on this
        // thread: the gap between presents restarts when it ends, on every return. The PNG's encode and write go
        // to a worker; FinishShotsAndClose waits for them before the run closes.
        struct RestartGap
        {
            Core::StartupClock::time_point& At;
            ~RestartGap() { At = Core::StartupClock::now(); }
        } restartGap{ m_LastPresentAt };
        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
            return Common::MakeError( "the swapchain went away before the captured frame could be collected" );
        if ( const auto folder = MakeShotFolder( std::filesystem::path( file ) ); !folder )
            return Common::MakeError( folder.GetError() );
        // The copy was submitted with this frame; waiting is what makes the staging buffer readable.
        Graphic::Renderer::GetInstance().WaitDeviceIdle();
        uint32_t width  = 0;
        uint32_t height = 0;
        auto     pixels = swapChain->TakeCapturedFrameRGBA8( width, height );
        if ( !pixels )
            return Common::MakeError( pixels.GetError() );
        stbi_flip_vertically_on_write( 0 ); // stb's one global, set on this thread and never by a worker
        m_ShotWrites.push_back( Common::JobSystem::Get().Async(
             [file, width, height, frame = m_PresentedFrames,
              rgba = pixels.ExtractValue()]() noexcept -> Common::BoolResultStr
             {
                 if ( stbi_write_png( file.c_str(), static_cast<int>( width ), static_cast<int>( height ), 4,
                                      rgba.data(), static_cast<int>( width ) * 4 ) == 0 )
                     return Common::MakeFormattedError<bool>( "stb_image_write refused to write '{}'", file );
                 LOG_INFO( "[Shot] wrote presented frame {} -> {} ({}x{})", frame, file, width, height );
                 return BOOLSUCCESS;
             } ) );
        return BOOLSUCCESS;
    }

    void RuntimeLayer::WriteBootReportIfAsked()
    {
        const auto& shot = RuntimeShot::Get();
        if ( shot.BootReport.empty() )
            return;
        Core::BootReport report;
        // FIRST PAINT: the application's boot cover's first picture (it paints before any layer runs), else this
        // host's first tick. FIRST LOADING: the authored picture's first time on screen, whichever showed it.
        const double coverPicture = m_Cover != nullptr ? m_Cover->FirstPictureMs() : 0.0;
        report.FirstPaintMs       = coverPicture > 0.0 ? coverPicture : m_CoverHandoffMs;
        report.FirstLoadingMs     = coverPicture > 0.0 && ( m_FirstLoadingMs == 0.0 || coverPicture < m_FirstLoadingMs )
                                         ? coverPicture
                                         : m_FirstLoadingMs;
        report.LoadingLagMs       = std::max( 0.0, report.FirstLoadingMs - report.FirstPaintMs );
        report.CoverHandoffMs     = m_CoverHandoffMs;
        report.FirstGameFrameMs   = m_FirstGameFrameMs;
        // THE LONGEST GAP, one owner per phase: the cover's paints while it was held, the presenter's presents
        // while it held the screen, then this host's presents from the hand-back on (the frame shot's read-back
        // taken out, RestartGap). The largest, named by its owner ('cover:', 'presenter:' or 'host:' before the
        // step label) - the BOOT's, frozen at the first write (the watch after the first game frame): a travel's
        // rewrite reports its own gap apart.
        if ( !m_BootGap )
        {
            m_BootGap.emplace( m_HostGapMs,
                               "host:" + ( m_HostGapAt.empty() ? std::string( "none" ) : m_HostGapAt ) );
            if ( m_BootPresenterGap && m_BootPresenterGap->first > m_BootGap->first )
                m_BootGap.emplace( m_BootPresenterGap->first,
                                   "presenter:" + ( m_BootPresenterGap->second.empty()
                                                         ? std::string( "none" )
                                                         : m_BootPresenterGap->second ) );
            const double coverGap = m_Cover != nullptr ? m_Cover->LongestPaintGapMs() : 0.0;
            if ( m_Cover != nullptr && coverGap >= m_BootGap->first )
                m_BootGap.emplace( coverGap, "cover:" + m_Cover->LongestPaintGapAt() );
        }
        report.LongestGapMs = m_BootGap->first;
        report.LongestGapAt = m_BootGap->second;
        const Graphic::PipelineBuilds::CompileStats pipelines = Graphic::PipelineBuilds::ReadCompileStats();
        report.SlowestPipelineMs = pipelines.SlowestMs;
        report.SlowestPipeline   = pipelines.Slowest;
        report.PipelinesCreated  = pipelines.Created;
        report.PipelinesCacheHit = pipelines.CacheHit;
        report.TravelLoadingMs   = m_TravelLoadingMs;
        report.TravelGapMs       = m_TravelGapMs;
        report.TravelFrameMs     = m_TravelFrameMs;
        // THE MOVIE AND THE WATCH AFTER THE REVEAL (LOAD-POPIN): the movie's first picture against the hand-off,
        // the world frames run under it, and what the world still loaded once the player saw it.
        report.MovieStartMs                 = m_MovieStartMs;
        report.MovieStartLagMs              = m_MovieStartMs > 0.0 ? m_MovieStartMs - m_CoverHandoffMs : 0.0;
        // The hand-off is this layer's first tick, after the first boot slice; the movie is set at the attach and
        // can be on screen before it. A negative lag is that, said here so the threshold's pass is read as it is.
        if ( report.MovieStartLagMs < 0.0 )
            LOG_INFO( "[Boot] the startup movie was on screen {:.1f} ms before this layer's first tick (hand-off "
                      "{:.1f} ms, movie {:.1f} ms)",
                      -report.MovieStartLagMs, m_CoverHandoffMs, m_MovieStartMs );
        report.MovieEndMs                   = m_MovieEndMs;
        report.WorldFramesUnderMovie        = m_WorldFramesUnderMovie;
        report.MipRaisesAfterReveal         = m_AfterReveal.MipRaises;
        report.ReadsAfterReveal             = m_AfterReveal.AssetReads;
        report.SyncLoadsAfterReveal         = m_AfterReveal.InFrameSyncLoads;
        report.MaterialPipelinesAfterReveal = m_AfterReveal.MaterialPipelines;
        // THE MOVIE'S PICTURES AND SOUND AND THE WAIT BEFORE THE WORLD (LOAD-ROOT): the overrun is the time the
        // movie stood on screen without playing - its time on screen less the media time it played.
        report.MoviePictures          = m_MovieStats.DecodedPictures;
        report.MoviePicturesPresented = m_MovieStats.PresentedPictures;
        report.MoviePicturesDropped   = m_MovieStats.DroppedPictures;
        report.MovieOverrunMs =
             m_MovieStartMs > 0.0 ? std::max( 0.0, ( m_MovieEndMs - m_MovieStartMs ) - m_MovieStats.PlayedMs ) : 0.0;
        report.MovieAudioUnderruns   = m_MovieStats.AudioUnderruns;
        report.MovieAudioSilenceMs   = m_MovieStats.AudioSilenceMs;
        report.WorldOpenMs           = m_WorldOpenMs;
        report.WorldFramesUnderCover = m_WorldFramesUnderCover;
        report.LongestSlotWaitMs     = m_BootSlotWaitMs;
        if ( const auto written = Core::WriteBootReport( shot.BootReport, report ); !written )
        {
            LOG_ERROR( "[Boot] the boot report: {}", written.GetError() );
            m_ShotExitCode = 1;
            return;
        }
        LOG_INFO( "[Boot] first paint {:.1f} ms, first loading screen {:.1f} ms, hand-off {:.1f} ms, world open {:.1f} "
                  "ms, first game frame {:.1f} ms, longest gap {:.1f} ms at '{}' (slot wait {:.1f} ms); movie "
                  "{:.1f}-{:.1f} ms over {} world frame(s) ({} under the cover), {}/{} picture(s) presented, {} "
                  "dropped, overrun {:.1f} ms, {} audio underrun(s); travel: screen {:.1f} ms, gap {:.1f} ms, frame "
                  "{:.1f} ms -> {}",
                  report.FirstPaintMs, report.FirstLoadingMs, report.CoverHandoffMs, report.WorldOpenMs,
                  report.FirstGameFrameMs, report.LongestGapMs, report.LongestGapAt, report.LongestSlotWaitMs,
                  report.MovieStartMs, report.MovieEndMs, report.WorldFramesUnderMovie, report.WorldFramesUnderCover,
                  report.MoviePicturesPresented, report.MoviePictures, report.MoviePicturesDropped,
                  report.MovieOverrunMs, report.MovieAudioUnderruns, report.TravelLoadingMs, report.TravelGapMs,
                  report.TravelFrameMs, shot.BootReport );
    }

    void RuntimeLayer::BeginMeasuredTravel()
    {
        // THE WORLD'S OWN TRAVEL, the call a UI button or a script makes: queued now, begun at the next tick.
        if ( const auto opened = m_Scene->Travel().Open( m_Travel.Scene ); !opened )
        {
            LOG_ERROR( "[Travel] '{}': {}", m_Travel.Scene, opened.GetError() );
            m_ShotExitCode = 1;
            FinishShotsAndClose(); // the game shot's PNG is on disk before the run fails
            return;
        }
        m_TravelStart = Core::StartupClock::now();
        LOG_INFO( "[Travel] to '{}', timed from this frame", m_Travel.Scene );
    }

    // A game present of the measured travel: before the switch's screen is held, and from the hand-back on (the
    // presenter's gaps over the hold are taken at the hand-back, ReleasePresenter).
    void RuntimeLayer::MeasureTravelPresent( const double gapMs )
    {
        if ( !m_TravelStart.has_value() || m_TravelFrameMs > 0.0 )
            return;
        m_TravelGapMs      = std::max( m_TravelGapMs, gapMs );
        const double since = MsSince( *m_TravelStart );
        if ( gapMs > 100.0 )
        {
            using Graphic::PipelineRole;
            const auto& builds = Graphic::PipelineBuilds::Get();
            LOG_INFO( "[Travel] present gap {:.1f} ms at {:.1f} ms, step '{}', pipelines finished {} pending {}", gapMs,
                      since, Core::MainThreadStep(),
                      builds.Finished( PipelineRole::Engine ) + builds.Finished( PipelineRole::Material ),
                      builds.Pending( PipelineRole::Engine ) + builds.Pending( PipelineRole::Material ) );
        }
        if ( m_TravelArrived && m_FrameShowsGame )
            m_TravelFrameMs = since;
    }

#endif // DESERT_DEV_INSTRUMENTS
} // namespace Desert::Player
