#include <Engine/UI/LoadingScreen/LoadingScreenComposer.hpp>

#include <Common/Core/Logger.hpp>

#include <chrono>
#include <fstream>
#include <iterator>

namespace Desert::UI
{
    namespace
    {
        [[nodiscard]] bool Ready( const std::future<std::shared_ptr<const LoadingScreenArt>>& job )
        {
            return job.valid() && job.wait_for( std::chrono::seconds( 0 ) ) == std::future_status::ready;
        }

        [[nodiscard]] bool Ready( const std::future<LoadingScreenPicture>& job )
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
                 [settings = m_Settings, root = m_AssetsRoot, font = m_FontFile, previous = m_Art,
                  queued = std::chrono::steady_clock::now()]() noexcept -> std::shared_ptr<const LoadingScreenArt>
                 {
                     const auto start = std::chrono::steady_clock::now();
                     auto       art   = std::make_shared<LoadingScreenArt>();
                     art->Background  = DecodeNamed( settings.Background, root, "background" );
                     art->Logo        = DecodeNamed( settings.Logo, root, "logo" );
                     art->FontTtf     = previous ? previous->FontTtf : ReadFont( font );
                     const auto end   = std::chrono::steady_clock::now();
                     LOG_INFO( "[LoadingScreen] art queued {:.1f} ms decode {:.1f} ms",
                               std::chrono::duration<double, std::milli>( start - queued ).count(),
                               std::chrono::duration<double, std::milli>( end - start ).count() );
                     return art;
                 } );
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
        if ( !m_ComposeJob.valid() && artCurrent && m_Wanted &&
             ( !m_Composed || !Same( *m_Wanted, *m_Composed ) ) )
        {
            m_Composed   = m_Wanted;
            m_ComposeJob = m_Jobs.Async(
                 [settings = m_Settings, art = m_Art, key = *m_Wanted, revision = ++m_Revision,
                  queued = std::chrono::steady_clock::now()]() noexcept
                 {
                     const auto start   = std::chrono::steady_clock::now();
                     auto       picture = ComposeLoadingScreen( settings, *art, key.Width, key.Height, key.State, revision );
                     const auto end     = std::chrono::steady_clock::now();
                     LOG_INFO( "[LoadingScreen] compose queued {:.1f} ms built {:.1f} ms {}x{}",
                               std::chrono::duration<double, std::milli>( start - queued ).count(),
                               std::chrono::duration<double, std::milli>( end - start ).count(), key.Width,
                               key.Height );
                     return picture;
                 } );
        }
        return finished;
    }
} // namespace Desert::UI
