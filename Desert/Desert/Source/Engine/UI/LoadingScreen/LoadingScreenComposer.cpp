#include <Engine/UI/LoadingScreen/LoadingScreenComposer.hpp>

#include <Common/Core/Logger.hpp>

#include <chrono>
#include <fstream>
#include <iterator>

namespace Desert::UI
{
    namespace
    {
        template <typename T>
        [[nodiscard]] bool Ready( const std::future<T>& job )
        {
            return job.valid() && job.wait_for( std::chrono::seconds( 0 ) ) == std::future_status::ready;
        }

        // A missing image is named and the screen is composed without it: the loading screen is the thing that
        // must always show, and the error is in the log for the author.
        [[nodiscard]] std::shared_ptr<const LoadingArt>
        DecodeNamed( const Project::LoadingArtRef& ref, const std::filesystem::path& root, const char* role )
        {
            if ( !ref.IsSet() )
                return nullptr;
            auto art = DecodeLoadingArt( ref, root );
            if ( !art )
            {
                LOG_ERROR( "[LoadingScreen] the {} image is not shown: {}", role, art.GetError() );
                return nullptr;
            }
            return art.GetValue();
        }

        [[nodiscard]] std::vector<uint8_t> ReadFont( const std::filesystem::path& file )
        {
            std::ifstream in( file, std::ios::binary );
            if ( !in )
            {
                LOG_ERROR( "[LoadingScreen] the font '{}' cannot be opened: the tip and stage text are not shown",
                           file.string() );
                return {};
            }
            return std::vector<uint8_t>( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
        }
    } // namespace

    LoadingScreenComposer::LoadingScreenComposer( Common::JobSystem& jobs, std::filesystem::path assetsRoot,
                                                  std::filesystem::path fontFile )
         : m_Jobs( jobs ), m_AssetsRoot( std::move( assetsRoot ) ), m_FontFile( std::move( fontFile ) )
    {
    }

    LoadingScreenComposer::~LoadingScreenComposer()
    {
        if ( m_ArtJob.valid() )
            m_ArtJob.wait();
        if ( m_ComposeJob.valid() )
            m_ComposeJob.wait();
        if ( m_BackdropJob.valid() )
            m_BackdropJob.wait();
    }

    bool LoadingScreenComposer::Same( const Key& a, const Key& b )
    {
        return a.Width == b.Width && a.Height == b.Height && a.Generation == b.Generation &&
               a.State.Stage == b.State.Stage && a.State.Fraction == b.State.Fraction &&
               a.State.TipIndex == b.State.TipIndex && a.State.Development == b.State.Development;
    }

    void LoadingScreenComposer::SetSettings( const Project::LoadingScreenSettings& settings )
    {
        if ( m_HasSettings && settings == m_Settings )
            return;
        m_Settings    = settings;
        m_HasSettings = true;
        ++m_Generation;
        if ( m_Wanted )
            m_Wanted->Generation = m_Generation;
    }

    void LoadingScreenComposer::Request( uint32_t width, uint32_t height, const LoadingScreenState& state )
    {
        // The bar fraction is motion, not picture: it is drawn by the painters, so it never recomposes.
        LoadingScreenState still = state;
        still.Fraction           = 0.0f;
        m_Wanted                 = Key{ width, height, std::move( still ), m_Generation };
    }

    std::shared_ptr<const LoadingScreenPicture> LoadingScreenComposer::Poll()
    {
        if ( !m_HasSettings )
            return nullptr;

        if ( Ready( m_ArtJob ) )
        {
            m_Art           = m_ArtJob.get();
            m_ArtGeneration = m_ArtJobGeneration;
        }
        if ( !m_ArtJob.valid() && m_ArtGeneration != m_Generation )
        {
            m_ArtJobGeneration = m_Generation;
            m_ArtJob           = m_Jobs.Async(
                 [jobs = &m_Jobs, settings = m_Settings, root = m_AssetsRoot, font = m_FontFile, previous = m_Art,
                  queued = std::chrono::steady_clock::now()]() noexcept -> std::shared_ptr<const LoadingScreenArt>
                 {
                     const auto start = std::chrono::steady_clock::now();
                     auto       art   = std::make_shared<LoadingScreenArt>();
                     // The background, the logo and the font side by side; each index writes its own member.
                     // A parallel loop and not three joined futures: the caller works too, so the job never
                     // waits on work only another worker can run.
                     jobs->ParallelFor(
                          3,
                          [&]( size_t part )
                          {
                              if ( part == 0 )
                                  art->Background = DecodeNamed( settings.Background, root, "background" );
                              else if ( part == 1 )
                                  art->Logo = DecodeNamed( settings.Logo, root, "logo" );
                              else
                                  art->FontTtf = previous ? previous->FontTtf : ReadFont( font );
                          },
                          Common::JobPriority::High );
                     const auto end = std::chrono::steady_clock::now();
                     LOG_INFO( "[LoadingScreen] art queued {:.1f} ms decode {:.1f} ms",
                               std::chrono::duration<double, std::milli>( start - queued ).count(),
                               std::chrono::duration<double, std::milli>( end - start ).count() );
                     return art;
                 },
                 Common::JobPriority::High );
        }

        if ( Ready( m_BackdropJob ) )
        {
            m_Backdrop    = std::make_shared<const LoadingScreenBackdrop>( m_BackdropJob.get() );
            m_BackdropKey = m_BackdropJobKey;
        }
        std::shared_ptr<const LoadingScreenPicture> finished;
        if ( Ready( m_ComposeJob ) )
        {
            LoadingScreenPicture picture = m_ComposeJob.get();
            // A picture of the screen before the last SetSettings is never shown.
            if ( m_Composed && m_Composed->Generation == m_Generation )
                finished = std::make_shared<const LoadingScreenPicture>( std::move( picture ) );
        }

        const bool artCurrent = m_Art && m_ArtGeneration == m_Generation;
        const bool idle       = !m_BackdropJob.valid() && !m_ComposeJob.valid();
        if ( !idle || !artCurrent || !m_Wanted )
            return finished;

        // The backdrop first, once per screen and size; then the overlay of the newest state over it.
        const BackdropKey wanted{ m_Wanted->Generation, m_Wanted->Width, m_Wanted->Height };
        if ( !m_Backdrop || !( m_BackdropKey == wanted ) )
        {
            m_BackdropJobKey = wanted;
            m_BackdropJob    = m_Jobs.Async(
                 [settings = m_Settings, art = m_Art, key = wanted,
                  queued = std::chrono::steady_clock::now()]() noexcept
                 {
                     const auto start    = std::chrono::steady_clock::now();
                     auto       backdrop = ComposeLoadingBackdrop( settings, *art, key.Width, key.Height );
                     const auto end      = std::chrono::steady_clock::now();
                     LOG_INFO( "[LoadingScreen] backdrop queued {:.1f} ms built {:.1f} ms {}x{}",
                               std::chrono::duration<double, std::milli>( start - queued ).count(),
                               std::chrono::duration<double, std::milli>( end - start ).count(), key.Width,
                               key.Height );
                     return backdrop;
                 },
                 Common::JobPriority::High );
        }
        else if ( !m_Composed || !Same( *m_Wanted, *m_Composed ) )
        {
            m_Composed   = m_Wanted;
            m_ComposeJob = m_Jobs.Async(
                 [settings = m_Settings, art = m_Art, backdrop = m_Backdrop, key = *m_Wanted,
                  revision = ++m_Revision, queued = std::chrono::steady_clock::now()]() noexcept
                 {
                     const auto start   = std::chrono::steady_clock::now();
                     auto       picture = ComposeLoadingOverlay( settings, *art, *backdrop, key.State, revision );
                     const auto end     = std::chrono::steady_clock::now();
                     LOG_INFO( "[LoadingScreen] compose queued {:.1f} ms built {:.1f} ms {}x{}",
                               std::chrono::duration<double, std::milli>( start - queued ).count(),
                               std::chrono::duration<double, std::milli>( end - start ).count(), key.Width,
                               key.Height );
                     return picture;
                 },
                 Common::JobPriority::High );
        }
        return finished;
    }
} // namespace Desert::UI
