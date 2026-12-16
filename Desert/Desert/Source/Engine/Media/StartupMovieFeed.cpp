#include <Engine/Media/StartupMovieFeed.hpp>

#include <Engine/Media/MediaAudioOutput.hpp>
#include <Engine/Media/MediaTexture.hpp>

#include <Audio/AudioEngine.hpp>

#include <Common/Core/EngineThread.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Profiler.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <utility>

namespace Desert::Media
{
    namespace
    {
        constexpr std::size_t kPoolPictures = 3;    ///< the newest, the one the presenter still uploads, the next
        constexpr double      kMaxBeatDelta = 0.25; ///< s: a stalled beat does not jump a movie on the beat clock

        /// One output coordinate's two source samples and the weight of the second (bilinear).
        struct Tap
        {
            uint32_t I0 = 0;
            uint32_t I1 = 0;
            float    W  = 0.0f;
        };

        /// Pixel centres of @p dst over @p src, clamped to the edge samples.
        void MakeTaps( const uint32_t src, const uint32_t dst, std::vector<Tap>& taps )
        {
            taps.resize( dst );
            const double step = static_cast<double>( src ) / static_cast<double>( dst );
            for ( uint32_t d = 0; d < dst; ++d )
            {
                const double s  = std::clamp( ( d + 0.5 ) * step - 0.5, 0.0, static_cast<double>( src - 1 ) );
                const auto   i0 = static_cast<uint32_t>( s );
                taps[d]         = Tap{ .I0 = i0,
                                       .I1 = std::min( i0 + 1, src - 1 ),
                                       .W  = static_cast<float>( s - static_cast<double>( i0 ) ) };
            }
        }

        /// The size the picture is converted at: the frame fit inside the target, aspect kept, never enlarged.
        std::pair<uint32_t, uint32_t> FitInside( const uint32_t srcW, const uint32_t srcH, const uint32_t dstW,
                                                 const uint32_t dstH )
        {
            const double scale =
                 std::min( { 1.0, static_cast<double>( dstW ) / srcW, static_cast<double>( dstH ) / srcH } );
            return { std::max( 1u, static_cast<uint32_t>( std::lround( srcW * scale ) ) ),
                     std::max( 1u, static_cast<uint32_t>( std::lround( srcH * scale ) ) ) };
        }

        template <typename T>
        float Sample( const uint8_t* plane, const std::size_t index )
        {
            T value{};
            std::memcpy( &value, plane + index * sizeof( T ), sizeof( T ) );
            return static_cast<float>( value );
        }

        template <typename T>
        float Bilinear( const uint8_t* plane, const uint32_t stride, const Tap& x, const Tap& y )
        {
            const std::size_t row0 = static_cast<std::size_t>( y.I0 ) * stride;
            const std::size_t row1 = static_cast<std::size_t>( y.I1 ) * stride;
            const float a = std::lerp( Sample<T>( plane, row0 + x.I0 ), Sample<T>( plane, row0 + x.I1 ), x.W );
            const float b = std::lerp( Sample<T>( plane, row1 + x.I0 ), Sample<T>( plane, row1 + x.I1 ), x.W );
            return std::lerp( a, b, y.W );
        }

        void CopyFrame( const VideoFrame& from, VideoFrame& into )
        {
            into.PtsNs       = from.PtsNs;
            into.Width       = from.Width;
            into.Height      = from.Height;
            into.BitDepth    = from.BitDepth;
            into.Chroma      = from.Chroma;
            into.Matrix      = from.Matrix;
            into.FullRange   = from.FullRange;
            into.PlaneWidth  = from.PlaneWidth;
            into.PlaneHeight = from.PlaneHeight;
            for ( std::size_t i = 0; i < from.Planes.size(); ++i )
            {
                into.Planes[i].Allocate( from.Planes[i].size() );
                if ( !from.Planes[i].empty() )
                    std::memcpy( into.Planes[i].data(), from.Planes[i].data(), from.Planes[i].size() );
            }
        }
    } // namespace

    // A conversion's input, output and taps, shared by the crew; the feed touches it only while no band runs
    // (BandsLeft == 0).
    struct StartupMovieFeed::Conversion
    {
        VideoFrame                                Source; ///< a copy: the player replaces its frame on its Tick
        std::shared_ptr<UI::LoadingScreenPicture> Target;
        std::size_t                               MovieIndex = 0;
        bool                                      Wide       = false; ///< 16-bit samples
        std::vector<Tap>                          LumaX, LumaY, ChromaX, ChromaY;
        std::array<std::pair<uint32_t, uint32_t>, kBands> Rows{}; ///< each band's [begin, end) rows
        std::atomic<uint32_t>                             BandsLeft{ 0 };
    };

    namespace
    {
        // The Y'CbCr -> R'G'B' transform of the MediaYuvToRgb program (MediaTexture's GPU path), sampled
        // bilinearly at the picture's size: the matrix and the range come from the frame. The result stays in the
        // video's own transfer, which is the sRGB-encoded RGBA8 a LoadingScreenPicture carries.
        template <typename T>
        void ConvertRows( const VideoFrame& frame, const std::vector<Tap>& lumaX, const std::vector<Tap>& lumaY,
                          const std::vector<Tap>& chromaX, const std::vector<Tap>& chromaY,
                          UI::LoadingScreenPicture& out, const uint32_t rowBegin, const uint32_t rowEnd )
        {
            const float                  norm      = 1.0f / static_cast<float>( ( 1u << frame.BitDepth ) - 1u );
            const MediaColorCoefficients k         = CoefficientsFor( frame.Matrix );
            const float                  kg        = 1.0f - k.Kr - k.Kb;
            const bool                   hasChroma = !frame.Planes[1].empty() && !frame.Planes[2].empty();
            const uint8_t*               yPlane    = frame.Planes[0].data();
            const uint8_t*               uPlane    = frame.Planes[1].data();
            const uint8_t*               vPlane    = frame.Planes[2].data();
            for ( uint32_t row = rowBegin; row < rowEnd; ++row )
            {
                uint8_t* dst = out.Rgba.data() + static_cast<std::size_t>( row ) * out.Width * 4u;
                for ( uint32_t col = 0; col < out.Width; ++col, dst += 4 )
                {
                    float y  = Bilinear<T>( yPlane, frame.PlaneWidth[0], lumaX[col], lumaY[row] ) * norm;
                    float cb = 0.5f;
                    float cr = 0.5f;
                    if ( hasChroma )
                    {
                        cb = Bilinear<T>( uPlane, frame.PlaneWidth[1], chromaX[col], chromaY[row] ) * norm;
                        cr = Bilinear<T>( vPlane, frame.PlaneWidth[2], chromaX[col], chromaY[row] ) * norm;
                    }
                    if ( !frame.FullRange )
                    {
                        // Limited ("studio") range: luma 16..235, chroma 16..240 in 8-bit code values.
                        y  = ( y - 16.0f / 255.0f ) * ( 255.0f / 219.0f );
                        cb = ( cb - 128.0f / 255.0f ) * ( 255.0f / 224.0f );
                        cr = ( cr - 128.0f / 255.0f ) * ( 255.0f / 224.0f );
                    }
                    else
                    {
                        cb -= 128.0f / 255.0f;
                        cr -= 128.0f / 255.0f;
                    }
                    const float r = y + 2.0f * ( 1.0f - k.Kr ) * cr;
                    const float b = y + 2.0f * ( 1.0f - k.Kb ) * cb;
                    const float g = ( y - k.Kr * r - k.Kb * b ) / kg;
                    dst[0]        = static_cast<uint8_t>( std::clamp( r, 0.0f, 1.0f ) * 255.0f + 0.5f );
                    dst[1]        = static_cast<uint8_t>( std::clamp( g, 0.0f, 1.0f ) * 255.0f + 0.5f );
                    dst[2]        = static_cast<uint8_t>( std::clamp( b, 0.0f, 1.0f ) * 255.0f + 0.5f );
                    dst[3]        = 255;
                }
            }
        }
    } // namespace

    // ── LIFETIME ────────────────────────────────────────────────────────────────────────────────────────────────

    StartupMovieFeed::StartupMovieFeed( Core::LoadingMovieRequest request, std::unique_ptr<IMediaAudioSink> sound )
         : m_Request( std::move( request ) ), m_Sound( std::move( sound ) ),
           m_Conversion( std::make_unique<Conversion>() )
    {
        for ( uint32_t band = 0; band < kBands; ++band )
            m_Converters[band] = Common::StartEngineThread( std::format( "Media Convert #{}", band ),
                                                            Common::ThreadPriority::Normal,
                                                            [this, band]() noexcept { ConvertLoop( band ); } );
        m_Player.SetAudioSink( m_Sound.get() );
        m_Player.OnEndReached = [this] { m_Ended = true; };
        OpenFrom( 0 );
        PublishStats();
    }

    // The crew is joined before any member goes: a band still running writes into m_Conversion and its picture.
    StartupMovieFeed::~StartupMovieFeed()
    {
        StopConverters();
    }

    void StartupMovieFeed::StopConverters()
    {
        {
            const std::lock_guard lock( m_ConvertLock );
            m_ConvertStop = true;
        }
        m_ConvertWake.notify_all();
        for ( auto& converter : m_Converters )
            if ( converter.joinable() )
                converter.join();
    }

    void StartupMovieFeed::SetBlockOnTime( const bool block )
    {
        m_Player.SetBlockOnTime( block );
    }

    // ── THE SEQUENCE ────────────────────────────────────────────────────────────────────────────────────────────

    void StartupMovieFeed::OpenFrom( std::size_t index )
    {
        m_SubmittedSerial.reset();
        for ( ; index < m_Request.Movies.size(); ++index )
        {
            const std::filesystem::path& movie = m_Request.Movies[index];
            if ( const std::string error = m_Player.Open( MediaSource{ movie } ); !error.empty() )
            {
                LOG_ERROR( "[StartupMovies] '{}' is a listed startup movie and does not play: {}", movie.string(),
                           error );
                continue;
            }
            m_AwaitingShown = true; // Play comes with the first presented picture of it
            m_Index         = index;
            return;
        }
        m_Player.Close(); // the sound stops with the last movie
        m_AwaitingShown = false;
        m_Index         = m_Request.Movies.size();
    }

    void StartupMovieFeed::CountPlayed( const bool toTheEnd )
    {
        if ( m_Index >= m_Request.Movies.size() )
            return;
        // A movie played to its end is rewound by the player (its clock reads 0 again): it counts in full.
        m_PlayedMsBefore += toTheEnd ? m_Player.GetDuration() * 1000.0 : m_Player.PlayedMs();
    }

    void StartupMovieFeed::PublishStats()
    {
        Core::LoadingMovieStats stats;
        stats.DecodedPictures   = m_Player.DecodedPictures();
        stats.PresentedPictures = m_PresentedCount;
        stats.DroppedPictures   = m_Player.SkippedPictures() + m_PassedOver;
        if ( m_Finished.load( std::memory_order_acquire ) )
        {
            // Every decoded picture has its fate now: what was not presented never will be.
            stats.DroppedPictures = stats.DecodedPictures - stats.PresentedPictures;
        }
        stats.PlayedMs = m_PlayedMsBefore + ( m_Index < m_Request.Movies.size() ? m_Player.PlayedMs() : 0.0 );

        const std::lock_guard lock( m_StatsLock );
        if ( m_Sound )
        {
            // At the rate the player starts its sink at (MediaPlayer::Open).
            stats.AudioUnderruns = m_Sound->Underruns();
            stats.AudioSilenceMs =
                 static_cast<double>( m_Sound->SilentFrames() ) * 1000.0 / OpusAudioDecoder::kSampleRate;
        }
        else
        {
            // No device, or the sink is gone with the sequence's end: its counts stay as last published.
            stats.AudioUnderruns = m_Stats.AudioUnderruns;
            stats.AudioSilenceMs = m_Stats.AudioSilenceMs;
        }
        m_Stats = stats;
    }

    void StartupMovieFeed::EndSequence( const Core::StartupClock::time_point now )
    {
        // No band runs past here: the crew is joined before its conversion and the pictures go.
        StopConverters();
        m_Converting = false;
        m_Newest.reset();
        m_Pictures.clear();
        PublishStats(); // the sink's last counts, before it goes
        // The player is closed (OpenFrom ran past the list): the sink goes after it lets go of it.
        m_Player.SetAudioSink( nullptr );
        m_Sound.reset();
        m_FinishedAt.store( now.time_since_epoch().count(), std::memory_order_release );
        m_Finished.store( true, std::memory_order_release );
        PublishStats(); // Decoded = Presented + Dropped from here on
        const Core::LoadingMovieStats stats = Stats();
        LOG_INFO( "[StartupMovies] over after {} decoded picture(s): {} presented, {} dropped; {:.0f} ms played, {} "
                  "audio underrun(s), {:.0f} ms of silence",
                  stats.DecodedPictures, stats.PresentedPictures, stats.DroppedPictures, stats.PlayedMs,
                  stats.AudioUnderruns, stats.AudioSilenceMs );
    }

    std::shared_ptr<const UI::LoadingScreenPicture> StartupMovieFeed::Beat()
    {
        return BeatAt( Core::StartupClock::now() );
    }

    std::shared_ptr<const UI::LoadingScreenPicture>
    StartupMovieFeed::BeatAt( const Core::StartupClock::time_point now )
    {
        DESERT_PROFILE_SCOPE( "StartupMovieFeed: beat" );
        m_Returned = false;
        if ( m_Finished.load( std::memory_order_acquire ) )
            return nullptr;

        double delta = 0.0;
        if ( m_Begun )
            delta = std::clamp( std::chrono::duration<double>( now - m_LastBeat ).count(), 0.0, kMaxBeatDelta );
        m_Begun    = true;
        m_LastBeat = now;

        const std::size_t count = m_Request.Movies.size();
        if ( m_Index < count && !m_Request.WaitForCompletion && m_ContentReady.load( std::memory_order_acquire ) )
        {
            LOG_INFO( "[StartupMovies] the world is ready and the movies do not wait for completion: the sequence "
                      "ends" );
            CountPlayed( false );
            OpenFrom( count );
        }

        if ( m_SkipRequested.exchange( false, std::memory_order_acq_rel ) && m_Index < count &&
             m_Request.Skippable )
        {
            // A press made before the movie's picture was on screen is not a skip of it: the boot takes input too,
            // and a stray edge there ended a three-second movie after one frame (MEDIA-5).
            if ( !m_AwaitingShown )
            {
                LOG_INFO( "[StartupMovies] '{}' skipped by the player's press after {} presented picture(s)",
                          m_Request.Movies[m_Index].filename().string(), m_PresentedCount );
                CountPlayed( false );
                OpenFrom( m_Index + 1 );
            }
        }

        if ( m_Index < count )
        {
            // The next movie is opened HERE, after the player's Tick has returned, never from inside its
            // OnEndReached: reopening the player from within its own Tick would pull its state out from under it.
            m_Ended = false;
            m_Player.Tick( delta );
            if ( m_Player.GetState() == MediaPlayerState::Error )
            {
                LOG_ERROR( "[StartupMovies] '{}' failed while playing: {}", m_Request.Movies[m_Index].string(),
                           m_Player.Error() );
                CountPlayed( false );
                OpenFrom( m_Index + 1 );
            }
            else if ( m_Ended )
            {
                CountPlayed( true );
                OpenFrom( m_Index + 1 );
            }
        }

        if ( m_Index >= count )
        {
            EndSequence( now );
            return nullptr;
        }

        CollectConversion();
        StartConversion();
        PublishStats();
        m_Returned = m_Newest != nullptr;
        return m_Newest;
    }

    void StartupMovieFeed::NotifyPresented()
    {
        if ( !m_Returned || !m_Newest )
            return;
        const Core::StartupClock::rep at    = Core::StartupClock::now().time_since_epoch().count();
        Core::StartupClock::rep       unset = 0;
        m_FirstPresentedAt.compare_exchange_strong( unset, at, std::memory_order_acq_rel );
        if ( m_Newest->Revision != m_PresentedRevision )
        {
            m_PresentedRevision = m_Newest->Revision;
            ++m_PresentedCount;
            PublishStats();
        }
        if ( m_AwaitingShown && m_NewestMovie == m_Index && m_Index < m_Request.Movies.size() )
        {
            // The first picture of this movie is on screen: its clock (and its sound) starts now.
            m_AwaitingShown = false;
            m_Player.Play();
            LOG_INFO( "[StartupMovies] '{}' is on screen ({} of {})",
                      m_Request.Movies[m_Index].filename().string(), m_Index + 1, m_Request.Movies.size() );
        }
    }

    void StartupMovieFeed::RequestSkip()
    {
        m_SkipRequested.store( true, std::memory_order_release );
    }

    void StartupMovieFeed::NotifyContentReady()
    {
        m_ContentReady.store( true, std::memory_order_release );
    }

    // ── THE PICTURE ─────────────────────────────────────────────────────────────────────────────────────────────

    void StartupMovieFeed::CollectConversion()
    {
        if ( !m_Converting || m_Conversion->BandsLeft.load( std::memory_order_acquire ) != 0 )
            return;
        m_Converting                                      = false;
        std::shared_ptr<UI::LoadingScreenPicture> picture = std::move( m_Conversion->Target );
        picture->Revision                                 = ++m_Revision;
        m_NewestMovie                                     = m_Conversion->MovieIndex;
        m_Newest                                          = std::move( picture );
    }

    std::shared_ptr<UI::LoadingScreenPicture> StartupMovieFeed::FreePicture( const uint32_t width,
                                                                             const uint32_t height )
    {
        const std::size_t bytes = static_cast<std::size_t>( width ) * height * 4u;
        // Unshared = in the pool only: not the newest, not in the presenter's hands, not the crew's target.
        for ( const std::shared_ptr<UI::LoadingScreenPicture>& picture : m_Pictures )
        {
            if ( picture.use_count() != 1 )
                continue;
            picture->Width  = width;
            picture->Height = height;
            picture->Rgba.resize( bytes );
            return picture;
        }
        if ( m_Pictures.size() >= kPoolPictures )
            return nullptr;
        auto picture    = std::make_shared<UI::LoadingScreenPicture>();
        picture->Width  = width;
        picture->Height = height;
        picture->Rgba.resize( bytes );
        m_Pictures.push_back( picture );
        return picture;
    }

    void StartupMovieFeed::StartConversion()
    {
        if ( m_Converting )
            return; // one in flight: a frame decoded meanwhile is dropped (counted at the next submit)
        const VideoFrame* frame = m_Player.GetCurrentFrame();
        if ( frame == nullptr || frame->Width == 0 || frame->Height == 0 || frame->Planes[0].empty() )
            return;
        const uint64_t serial = m_Player.FrameSerial();
        if ( m_SubmittedSerial && *m_SubmittedSerial == serial )
            return;

        const auto [width, height] =
             FitInside( frame->Width, frame->Height, m_Request.TargetWidth, m_Request.TargetHeight );
        std::shared_ptr<UI::LoadingScreenPicture> target = FreePicture( width, height );
        if ( !target )
            return; // every picture is still held; the frame waits for the next beat or is dropped

        if ( m_SubmittedSerial && serial > *m_SubmittedSerial + 1 )
            m_PassedOver += serial - *m_SubmittedSerial - 1;
        m_SubmittedSerial = serial;

        Conversion& conversion = *m_Conversion;
        CopyFrame( *frame, conversion.Source );
        conversion.Target     = std::move( target );
        conversion.MovieIndex = m_Index;
        conversion.Wide       = frame->BytesPerSample() == 2;
        MakeTaps( frame->PlaneWidth[0], width, conversion.LumaX );
        MakeTaps( frame->PlaneHeight[0], height, conversion.LumaY );
        const bool hasChroma = !frame->Planes[1].empty() && !frame->Planes[2].empty();
        MakeTaps( hasChroma ? frame->PlaneWidth[1] : 1u, width, conversion.ChromaX );
        MakeTaps( hasChroma ? frame->PlaneHeight[1] : 1u, height, conversion.ChromaY );
        const uint32_t rowsPerBand = ( height + kBands - 1 ) / kBands;
        for ( uint32_t band = 0; band < kBands; ++band )
        {
            const uint32_t begin  = std::min( height, band * rowsPerBand );
            conversion.Rows[band] = { begin, std::min( height, begin + rowsPerBand ) };
        }
        conversion.BandsLeft.store( kBands, std::memory_order_relaxed );
        {
            // Published under the lock the crew reads the generation under: the fields above happen before.
            const std::lock_guard lock( m_ConvertLock );
            ++m_ConvertGeneration;
        }
        m_ConvertWake.notify_all();
        m_Converting = true;
    }

    void StartupMovieFeed::ConvertLoop( const uint32_t band ) noexcept
    {
        uint64_t seen = 0;
        for ( ;; )
        {
            {
                std::unique_lock lock( m_ConvertLock );
                m_ConvertWake.wait( lock, [&] { return m_ConvertStop || m_ConvertGeneration != seen; } );
                if ( m_ConvertStop )
                    return;
                seen = m_ConvertGeneration;
            }
            DESERT_PROFILE_SCOPE( "StartupMovieFeed: convert band" );
            Conversion&    c     = *m_Conversion;
            const uint32_t begin = c.Rows[band].first;
            const uint32_t end   = c.Rows[band].second;
            if ( c.Wide )
                ConvertRows<uint16_t>( c.Source, c.LumaX, c.LumaY, c.ChromaX, c.ChromaY, *c.Target, begin, end );
            else
                ConvertRows<uint8_t>( c.Source, c.LumaX, c.LumaY, c.ChromaX, c.ChromaY, *c.Target, begin, end );
            // The last band's release is what CollectConversion acquires: the whole picture happens before.
            c.BandsLeft.fetch_sub( 1, std::memory_order_acq_rel );
        }
    }

    // ── READERS ─────────────────────────────────────────────────────────────────────────────────────────────────

    bool StartupMovieFeed::Finished() const
    {
        return m_Finished.load( std::memory_order_acquire );
    }

    Core::StartupClock::time_point StartupMovieFeed::FirstPresentedAt() const
    {
        return Core::StartupClock::time_point(
             Core::StartupClock::duration( m_FirstPresentedAt.load( std::memory_order_acquire ) ) );
    }

    Core::StartupClock::time_point StartupMovieFeed::FinishedAt() const
    {
        return Core::StartupClock::time_point(
             Core::StartupClock::duration( m_FinishedAt.load( std::memory_order_acquire ) ) );
    }

    Core::LoadingMovieStats StartupMovieFeed::Stats() const
    {
        const std::lock_guard lock( m_StatsLock );
        return m_Stats;
    }
} // namespace Desert::Media

namespace Desert::Core
{
    Common::ResultStr<std::shared_ptr<LoadingMovie>> CreateStartupMovie( LoadingMovieRequest request )
    {
        if ( request.Movies.empty() )
            return Common::MakeFormattedError<std::shared_ptr<LoadingMovie>>(
                 "the startup movie sequence lists no movie" );
        if ( request.TargetWidth == 0 || request.TargetHeight == 0 )
            return Common::MakeFormattedError<std::shared_ptr<LoadingMovie>>(
                 "the startup movie's target extent is {}x{}: the picture has nowhere to fit", request.TargetWidth,
                 request.TargetHeight );

        std::unique_ptr<Media::IMediaAudioSink> sound;
        if ( Audio::AudioEngine::Get().HasDevice() )
            sound = std::make_unique<Media::MediaAudioOutput>();
        else
            LOG_WARN( "[StartupMovies] no audio device on this machine: the movies play their picture only" );

        std::shared_ptr<LoadingMovie> movie =
             std::make_shared<Media::StartupMovieFeed>( std::move( request ), std::move( sound ) );
        return Common::MakeSuccess( std::move( movie ) );
    }
} // namespace Desert::Core
