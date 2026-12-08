#include <Engine/Core/BootCoverHost.hpp>

#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Reflection/ReflectionRegistry.hpp>
#include <Engine/Reflection/ReflectionSerializer.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Projects/GameSettings.hpp>
#include <Projects/ProjectContext.hpp>

#include <Common/Core/Constants.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Json/Document.hpp>
#include <Common/Utilities/FileSystem.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <type_traits>
#include <utility>

namespace Desert::Core
{
    static_assert(
         std::is_same_v<BootCoverHost::Clock, StartupClock>,
         "the cover's clock is the start's clock: FirstPictureMs and the boot report count from one start" );

    namespace
    {
        // The cover of the Application on this thread (the window's thread). Installed by the host's constructor,
        // removed by its destructor (the KeepAliveScope pattern); every other thread has none.
        thread_local BootCoverHost* t_Host = nullptr;

        // The built-in face every loading screen's text is set in (FontService's default face, the same file).
        std::filesystem::path LoadingScreenFontFile()
        {
            return ::Common::Constants::Path::FONTS_PATH / "Roboto-Regular.ttf";
        }

        // What the boot compose job needs, copied on the main thread: the job reads no main-thread state.
        struct BootInputs
        {
            Project::LoadingScreenSettings ProjectScreen;
            std::filesystem::path          ScenePath; ///< empty: the project names no default scene
            std::filesystem::path          AssetsRoot;
            std::filesystem::path          FontFile;
            uint32_t                       Width = 0, Height = 0;
            UI::LoadingScreenState         State;
        };

        // The default scene's `Settings.LoadingScreen` (a .desce is the scene JSON; only that key is read). An
        // absent key is the default override ("the project default"), not an error; what cannot be read is said
        // in @p errors and the project default is shown.
        Project::LoadingScreenOverride ReadSceneOverride( const std::filesystem::path& scenePath,
                                                          std::vector<std::string>&    errors )
        {
            Project::LoadingScreenOverride sceneOverride;
            const auto                     text = ::Common::Utils::FileSystem::ReadFileContent( scenePath );
            if ( !text )
            {
                errors.push_back(
                     std::format( "the default scene '{}' could not be read for its loading screen: {}",
                                  scenePath.string(), text.GetError() ) );
                return sceneOverride;
            }
            const auto parsed = ::Common::Json::Parse( text.GetValue() );
            if ( !parsed )
            {
                errors.push_back( std::format( "the default scene '{}' is not JSON: {}", scenePath.string(),
                                               parsed.GetError() ) );
                return sceneOverride;
            }
            const ::Common::Json::Value& document = parsed.GetValue();
            const auto                   settings = ::Common::Json::Root( document ).Find( "Settings" );
            if ( !settings )
                return sceneOverride;
            const auto screen = settings->Find( "LoadingScreen" );
            if ( !screen )
                return sceneOverride;
            const Reflection::TypeInfo* const type =
                 Reflection::ReflectionRegistry::Get().Find( "LoadingScreenOverride" );
            if ( type == nullptr )
            {
                errors.push_back(
                     "LoadingScreenOverride is not a reflected type of this build: the scene's loading "
                     "screen cannot be read" );
                return sceneOverride;
            }
            // The wrong-type rule (ReflectionSerializer.hpp): a bad value keeps its default and is named.
            ::Common::Json::Issues issues;
            Reflection::DeserializeReflected( *type, &sceneOverride, *screen, issues );
            for ( const ::Common::Json::Issue& issue : issues )
                errors.push_back( std::format( "the default scene '{}': {}", scenePath.string(),
                                               ::Common::Json::Describe( issue ) ) );
            return sceneOverride;
        }

        // An image the screen names, decoded; null when none is set or it did not decode (said in @p errors: the
        // picture is composed without it, never with a stand-in).
        std::shared_ptr<const UI::LoadingArt> DecodeArt( const Project::LoadingArtRef& ref, const char* what,
                                                         const std::filesystem::path& assetsRoot,
                                                         std::vector<std::string>&    errors )
        {
            if ( !ref.IsSet() )
                return nullptr;
            auto decoded = UI::DecodeLoadingArt( ref, assetsRoot );
            if ( !decoded )
            {
                errors.push_back( std::format( "the loading screen's {} '{}' did not decode: {}", what, ref.Path,
                                               decoded.GetError() ) );
                return nullptr;
            }
            return decoded.ExtractValue();
        }

        double CoverMsBetween( const BootCoverHost::Clock::time_point from, const BootCoverHost::Clock::time_point to )
        {
            return std::chrono::duration<double, std::milli>( to - from ).count();
        }

        CoverRect ToCoverRect( const UI::LoadingRect& rect )
        {
            return CoverRect{ rect.X, rect.Y, rect.Width, rect.Height };
        }

        // THE BOOT COMPOSE (a JobSystem job): the default scene's override, the one resolution rule, the art, the
        // font, the picture.
        BootCoverHost::Composed ComposeBoot( const BootInputs& in ) noexcept
        {
            BootCoverHost::Composed              out;
            const Project::LoadingScreenOverride sceneOverride =
                 in.ScenePath.empty() ? Project::LoadingScreenOverride{}
                                      : ReadSceneOverride( in.ScenePath, out.Errors );
            const Project::LoadingScreenSettings& screen =
                 Project::ResolveLoadingScreen( sceneOverride, in.ProjectScreen );

            auto art        = std::make_shared<UI::LoadingScreenArt>();
            art->Background = DecodeArt( screen.Background, "background", in.AssetsRoot, out.Errors );
            art->Logo       = DecodeArt( screen.Logo, "logo", in.AssetsRoot, out.Errors );
            if ( auto font = ::Common::Utils::FileSystem::ReadByteFileContent( in.FontFile ); font )
                art->FontTtf = font.ExtractValue();
            else
                out.Errors.push_back(
                     std::format( "the loading screen's font '{}' could not be read, so it shows no "
                                  "text: {}",
                                  in.FontFile.string(), font.GetError() ) );

            out.Picture = std::make_shared<const UI::LoadingScreenPicture>(
                 UI::ComposeLoadingScreen( screen, *art, in.Width, in.Height, in.State, 1 ) );
            out.Art      = std::move( art );
            out.Screen   = screen;
            out.Stage    = in.State.Stage;
            out.TipIndex = in.State.TipIndex;
            return out;
        }
    } // namespace

    BootCoverHost::BootCoverHost( Window& window, const Clock::time_point processStart )
         : m_Window( window ), m_ProcessStart( processStart ), m_OuterHost( t_Host )
    {
        t_Host = this;
        // A per-launch first tip (UE's loading screens rotate from a random one): the launch's wall-clock second.
        m_TipBase = static_cast<uint32_t>( std::chrono::duration_cast<std::chrono::seconds>(
                                                std::chrono::system_clock::now().time_since_epoch() )
                                                .count() );
    }

    BootCoverHost::~BootCoverHost()
    {
        if ( m_Held.load( std::memory_order_acquire ) )
            m_Window.EndCover();
        // Hosts nest on one thread and die in reverse order of installation.
        t_Host = m_OuterHost;
    }

    BootCover* ApplicationBootCover()
    {
        return t_Host;
    }

    // ===== BootCover
    // ===================================================================================================

    void BootCoverHost::SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture )
    {
        // A released cover paints nothing again: a picture given after Release is not kept. The held flag is read
        // under the lock Release turns it under, so no picture lands after Release dropped the pending one.
        const std::scoped_lock lock( m_PendingMutex );
        if ( m_Held.load( std::memory_order_acquire ) )
            m_Pending = std::move( picture );
    }

    void BootCoverHost::SetProgress( const float fraction )
    {
        m_Progress.store( std::clamp( fraction, 0.0f, 1.0f ), std::memory_order_relaxed );
    }

    bool BootCoverHost::IsHeld() const
    {
        return m_Held.load( std::memory_order_acquire );
    }

    void BootCoverHost::Release()
    {
        {
            const std::scoped_lock lock( m_PendingMutex );
            if ( !m_Held.exchange( false, std::memory_order_acq_rel ) )
                return;
            m_Pending.reset();
        }
        m_Window.EndCover();
        // A cover that never showed a picture (its compose failed or had not finished) still gives the window to
        // the screen: the swapchain presents into it from the caller's next frame.
        if ( !m_WindowShown )
        {
            m_Window.Show();
            m_WindowShown = true;
        }
        // The picture, the art and a compose in flight are the cover's alone: freed with it (the job finishes and
        // drops its result).
        m_Shown.reset();
        m_Art.reset();
        m_MotionAreas.clear();
        m_Compose = {};
    }

    double BootCoverHost::FirstPictureMs() const
    {
        return m_FirstPictureMs.load( std::memory_order_acquire );
    }

    double BootCoverHost::LongestPaintGapMs() const
    {
        const std::scoped_lock lock( m_GapMutex );
        return m_LongestGapMs;
    }

    std::string BootCoverHost::LongestPaintGapAt() const
    {
        const std::scoped_lock lock( m_GapMutex );
        return m_LongestGapAt;
    }

    // ===== The host's own
    // =============================================================================================

    void BootCoverHost::StartBootPicture()
    {
        BootInputs in;
        in.ProjectScreen     = Project::CurrentGameSettings().LoadingScreen;
        in.ScenePath         = Project::ProjectContext::DefaultScenePath();
        in.AssetsRoot        = ::Common::Constants::Path::ASSETS_PATH;
        in.FontFile          = LoadingScreenFontFile();
        // In framebuffer pixels (Retina: twice the points), the size the swapchain presents at: the hand-off to
        // the first Vulkan frame shows the same pixels, not a scaled-up picture.
        const glm::uvec2 pixels = m_Window.GetFramebufferSize();
        in.Width             = std::max( 1u, pixels.x );
        in.Height            = std::max( 1u, pixels.y );
        in.State.Stage       = m_Stage;
        in.State.Fraction    = m_Progress.load( std::memory_order_relaxed );
        in.State.TipIndex    = m_TipBase;
        in.State.Development = DESERT_DEV_INSTRUMENTS != 0;
        m_Compose            = ::Common::JobSystem::Get().Async( [in = std::move( in )]() noexcept
                                                      { return ComposeBoot( in ); }, ::Common::JobPriority::High );
    }

    void BootCoverHost::SetStage( const std::string_view stage )
    {
        m_Stage.assign( stage );
    }

    void BootCoverHost::NoteHandOffPresent()
    {
        // The cover owns the gap while held plus this one hand-off sample; later presents are the presenter's gap.
        if ( m_Held.load( std::memory_order_acquire ) || m_HandOffSampled )
            return;
        m_HandOffSampled = true;
        const Clock::time_point now = Clock::now();
        std::optional<double>   gap;
        std::string             lastPaintAt;
        {
            const std::scoped_lock lock( m_GapMutex );
            if ( m_LastPaint )
                gap = CoverMsBetween( *m_LastPaint, now );
            lastPaintAt = m_LastPaintAt;
        }
        RecordPaint( now );
        if ( gap )
        {
            LOG_INFO( "[BootCover] hand-off gap {:.1f} ms (last cover paint at '{}')", *gap, lastPaintAt );
        }
        else
        {
            LOG_INFO( "[BootCover] hand-off: no cover paint before the presenter's first present" );
        }
    }

    std::shared_ptr<const UI::LoadingScreenPicture> BootCoverHost::Picture()
    {
        if ( m_Held.load( std::memory_order_acquire ) )
            AdoptComposed();
        return m_Shown;
    }

    float BootCoverHost::Progress() const
    {
        return m_Progress.load( std::memory_order_relaxed );
    }

    const std::string& BootCoverHost::Stage() const
    {
        return m_Stage;
    }

    double BootCoverHost::MinVisibleStep() const
    {
        const int32_t barWidth = m_Shown ? m_Shown->Layout.Bar.Width : 0;
        const double  pixels =
             barWidth > 0 ? double( barWidth ) : double( std::max( 1u, m_Window.GetFramebufferSize().x ) );
        return std::clamp( 1.0 / pixels, 1e-4, 0.1 );
    }

    bool BootCoverHost::StageShown() const
    {
        if ( !m_Screen )
            return false;
        switch ( m_Screen->ShowStage )
        {
            case Project::LoadingStageVisibility::Always:
                return true;
            case Project::LoadingStageVisibility::DevOnly:
                return DESERT_DEV_INSTRUMENTS != 0;
            case Project::LoadingStageVisibility::Never:
                return false;
        }
        return false;
    }

    double BootCoverHost::MsSinceStart( const Clock::time_point now ) const
    {
        return CoverMsBetween( m_ProcessStart, now );
    }

    void BootCoverHost::AdoptComposed()
    {
        if ( !m_Compose.valid() || m_Compose.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
            return;
        Composed composed = m_Compose.get();
        for ( const std::string& error : composed.Errors )
            LOG_ERROR( "[BootCover] {}", error );
        if ( composed.Screen )
            m_Screen = std::move( composed.Screen );
        if ( composed.Art )
            m_Art = std::move( composed.Art );
        // A layer's own picture has taken the cover over: the host's compose is not shown any more.
        if ( m_External )
            return;
        m_ComposedStage = std::move( composed.Stage );
        m_ComposedTip   = composed.TipIndex;
        if ( composed.Picture && composed.Picture->Width > 0 && composed.Picture->Height > 0 )
        {
            ShowPicture( std::move( composed.Picture ) );
            return;
        }
        if ( !m_WindowShown )
        {
            LOG_ERROR(
                 "[BootCover] the loading screen could not be composed; the window is shown without it until "
                 "the first frame" );
            m_Window.Show();
            m_WindowShown = true;
        }
    }

    void BootCoverHost::StartRecompose( const uint32_t width, const uint32_t height, const uint32_t tipIndex )
    {
        UI::LoadingScreenState state;
        state.Stage             = m_Stage;
        state.Fraction          = m_Progress.load( std::memory_order_relaxed );
        state.TipIndex          = tipIndex;
        state.Development       = DESERT_DEV_INSTRUMENTS != 0;
        const uint64_t revision = m_Shown ? m_Shown->Revision + 1 : 1;
        m_Compose               = ::Common::JobSystem::Get().Async(
             [screen = *m_Screen, art = m_Art, width, height, state = std::move( state ), revision]() noexcept
             {
                 Composed out;
                 out.Picture = std::make_shared<const UI::LoadingScreenPicture>(
                      UI::ComposeLoadingScreen( screen, *art, width, height, state, revision ) );
                 out.Stage    = state.Stage;
                 out.TipIndex = state.TipIndex;
                 return out;
             },
             ::Common::JobPriority::High );
    }

    void BootCoverHost::ShowPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture )
    {
        m_Shown = std::move( picture );
        m_MotionAreas.clear();
        for ( const UI::LoadingRect& area : { m_Shown->Layout.Bar, m_Shown->Layout.Spinner } )
            if ( area.Width > 0 && area.Height > 0 )
                m_MotionAreas.push_back( ToCoverRect( area ) );

        CoverPicture cover;
        cover.Width       = m_Shown->Width;
        cover.Height      = m_Shown->Height;
        cover.Rgba        = m_Shown->Rgba;
        cover.MotionAreas = m_MotionAreas;
        if ( !m_Window.ShowCover( cover ) )
        {
            // The window said why (its log line); it still goes on screen, without the picture, rather than stay
            // hidden behind a cover that cannot paint.
            if ( !m_WindowShown )
            {
                m_Window.Show();
                m_WindowShown = true;
            }
            return;
        }
        m_WindowShown  = true;
        const auto now = Clock::now();
        if ( m_FirstPictureMs.load( std::memory_order_relaxed ) == 0.0 )
        {
            m_FirstPictureMs.store( MsSinceStart( now ), std::memory_order_release );
            m_PictureSince = now;
        }
        RecordPaint( now );
        // The motion goes over the new picture now, not a period later.
        PaintMotion( now );
    }

    void BootCoverHost::PaintMotion( const Clock::time_point now )
    {
        m_LastMotion = now;
        if ( !m_Shown || !m_Screen )
            return;
        // A screen without motion is a still picture the window keeps on its own: the main thread answering on
        // time is the paint, so the gap still measures the waits between answers.
        if ( m_Screen->Progress == Project::LoadingProgressStyle::None )
        {
            RecordPaint( now );
            return;
        }
        const std::vector<UI::LoadingRect> motion = UI::LoadingScreenMotion(
             m_Shown->Layout, *m_Screen, m_Progress.load( std::memory_order_relaxed ), MsSinceStart( now ) );
        std::vector<CoverRect> rects;
        rects.reserve( motion.size() );
        for ( const UI::LoadingRect& rect : motion )
            rects.push_back( ToCoverRect( rect ) );
        if ( m_Window.PaintCoverMotion( rects, m_Screen->Accent ) )
            RecordPaint( now );
    }

    void BootCoverHost::PaintDue()
    {
        if ( !m_Held.load( std::memory_order_acquire ) )
            return;
        AdoptComposed();

        // A layer's picture: shown at once, and from now on the only source of pictures.
        std::shared_ptr<const UI::LoadingScreenPicture> pending;
        {
            const std::scoped_lock lock( m_PendingMutex );
            pending = std::move( m_Pending );
        }
        if ( pending && pending->Width > 0 && pending->Height > 0 )
        {
            m_External = true;
            m_Compose  = {};
            ShowPicture( std::move( pending ) );
        }

        const Clock::time_point now = Clock::now();
        // RECOMPOSE ON A WORKER when what the host's own picture carries is out of date: the window's size (a
        // maximise on show, a resize), the stage line, the tip. One compose in flight; the picture shown meanwhile
        // is scaled to the window by the painter.
        // A minimised window (0x0 framebuffer) keeps the picture it had.
        const glm::uvec2 pixels = m_Window.GetFramebufferSize();
        if ( !m_External && m_Shown && m_Screen && m_Art && !m_Compose.valid() && pixels.x > 0 && pixels.y > 0 )
        {
            const uint32_t width  = pixels.x;
            const uint32_t height = pixels.y;
            // The tip turns every TipSeconds from the first picture on (a single tip never changes).
            const uint32_t tip =
                 m_Screen->Tips.size() > 1 && m_Screen->TipSeconds > 0.0f
                      ? m_TipBase + static_cast<uint32_t>( CoverMsBetween( m_PictureSince, now ) /
                                                           ( 1000.0 * double( m_Screen->TipSeconds ) ) )
                      : m_ComposedTip;
            const bool stageChanged = StageShown() && m_Stage != m_ComposedStage;
            if ( width != m_Shown->Width || height != m_Shown->Height || stageChanged || tip != m_ComposedTip )
                StartRecompose( width, height, tip );
        }

        if ( CoverMsBetween( m_LastMotion, now ) >= kBootCoverPeriodMs )
            PaintMotion( now );
    }

    void BootCoverHost::RecordPaint( const Clock::time_point now )
    {
        const std::scoped_lock lock( m_GapMutex );
        if ( m_LastPaint )
        {
            const double gap = CoverMsBetween( *m_LastPaint, now );
            if ( gap > m_LongestGapMs )
            {
                m_LongestGapMs = gap;
                m_LongestGapAt.assign( MainThreadStep() );
            }
        }
        m_LastPaint = now;
        m_LastPaintAt.assign( MainThreadStep() );
    }
} // namespace Desert::Core
