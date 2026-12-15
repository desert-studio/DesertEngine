#pragma once

// THE STARTUP MOVIE SEQUENCE ON THE LOADING PRESENTER (Core::LoadingMovie; LOAD-POPIN). UE's
// FDefaultGameMoviePlayer: the movies a project lists play one after another while the game loads behind them, and
// the thread that ticks them is the loading presenter's, never the game's - a world frame of seconds does not stop
// the picture.
//
// The feed is the SEQUENCE (the play order, a failed movie passed over, the skip, the content-ready end) and the
// TRANSPORT (one MediaPlayer reopened per movie, its sound through the sink handed in). Its picture is a
// UI::LoadingScreenPicture the presenter uploads like the loading screen's: the newest decoded frame, converted
// from Y'CbCr to RGBA8 and fit inside the request's target extent (bilinear, never enlarged: the presenter's
// blit scales it to the screen) by the feed's own crew of kBands threads ("Media Convert #i"), one row band
// each - never by JobSystem workers, whom the boot's jobs occupy while the movie plays (LOAD-ROOT: a conversion
// waiting for a worker left 87-91 of 420 pictures on screen; UE converts on its own, MediaShaders.cpp:700). One
// conversion is in flight at a time; a decoded frame that arrives while it runs is not converted, and counted as
// dropped.
//
// THE STATS (Core::LoadingMovieStats) are one snapshot the owner thread publishes after every Beat and
// NotifyPresented: Decoded from the player, Presented from NotifyPresented, Dropped = the player's skipped
// pictures plus the decoded pictures the conversion passed over; once Finished it is Decoded - Presented (the
// pictures still queued or converted unseen when a movie ended are dropped too). The sound's underruns and
// silence come from the sink; PlayedMs sums the movies' clocks, a movie played to its end counted in full.
//
// A movie opens ON ITS FIRST FRAME AND PAUSED: its clock (and its sound) starts at the first presented picture of
// it, not at the open - a boot hitch between the two would otherwise be time the movie "played" unseen.
//
// THREADS: constructed on the main thread (the first movie is opened there, so its open never costs a present).
// From the first Beat on the presenter thread owns the player. RequestSkip, NotifyContentReady and the readers
// are any thread's.

#include <Engine/Core/LoadingMovie.hpp>
#include <Engine/Media/MediaPlayer.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace Desert::Media
{
    class StartupMovieFeed final : public Core::LoadingMovie
    {
    public:
        /// Main thread. Opens the first listed movie that opens (each one that does not is logged with its path).
        /// @p sound null: the movie's clock is the steady clock of the beats (no audio device).
        /// The conversion crew starts here and is joined by the sequence's end or the destructor.
        StartupMovieFeed( Core::LoadingMovieRequest request, std::unique_ptr<IMediaAudioSink> sound );
        ~StartupMovieFeed() override;
        StartupMovieFeed( const StartupMovieFeed& )            = delete; // OnEndReached captures `this`
        StartupMovieFeed& operator=( const StartupMovieFeed& ) = delete;

        [[nodiscard]] std::shared_ptr<const UI::LoadingScreenPicture> Beat() override;
        void                                                          NotifyPresented() override;

        void RequestSkip() override;
        void NotifyContentReady() override;

        [[nodiscard]] bool                           Finished() const override;
        [[nodiscard]] Core::StartupClock::time_point FirstPresentedAt() const override;
        [[nodiscard]] Core::StartupClock::time_point FinishedAt() const override;
        [[nodiscard]] Core::LoadingMovieStats        Stats() const override;

        /// Beat with the clock given (Beat() passes StartupClock::now()): an offline driver of the sequence, which
        /// with SetBlockOnTime runs faster than real time. Presenter thread.
        [[nodiscard]] std::shared_ptr<const UI::LoadingScreenPicture> BeatAt( Core::StartupClock::time_point now );
        /// Forwarded to the player (MediaPlayer::SetBlockOnTime) for an offline driver. Before the first Beat.
        void SetBlockOnTime( bool block );

        /// Index into the request's list of the movie playing now; the list's size once over. Owner thread.
        [[nodiscard]] std::size_t CurrentIndex() const
        {
            return m_Index;
        }
        /// The transport, for the owner thread only.
        [[nodiscard]] const MediaPlayer& Player() const
        {
            return m_Player;
        }

    private:
        static constexpr uint32_t kBands = 4; ///< row bands per conversion, one crew thread each

        struct Conversion; ///< one converted picture in flight, shared with the crew

        void                                                    OpenFrom( std::size_t index );
        /// Adds the movie being left to the played time: in full when it played to its end, else its clock.
        void                                                    CountPlayed( bool toTheEnd );
        void                                                    PublishStats();
        void                                                    ConvertLoop( uint32_t band ) noexcept;
        void                                                    StopConverters();
        void                                                    EndSequence( Core::StartupClock::time_point now );
        void                                                    CollectConversion();
        void                                                    StartConversion();
        [[nodiscard]] std::shared_ptr<UI::LoadingScreenPicture> FreePicture( uint32_t width, uint32_t height );

        const Core::LoadingMovieRequest  m_Request;
        std::unique_ptr<IMediaAudioSink> m_Sound;  // declared before the player: the player holds its pointer
        MediaPlayer                      m_Player; // and goes first

        // The owner thread's (the main thread until the first Beat, the presenter thread from then on).
        std::size_t                                            m_Index = 0;
        bool                                                   m_Ended = false; ///< by OnEndReached in Tick
        bool                                                   m_AwaitingShown = false; ///< opened, paused
        bool                                                   m_Begun         = false; ///< a Beat ran
        Core::StartupClock::time_point                         m_LastBeat{};
        std::unique_ptr<Conversion>                            m_Conversion;         ///< reused while idle
        bool                                                   m_Converting = false; ///< the crew has it
        std::optional<uint64_t>                                m_SubmittedSerial;    ///< of the current movie
        std::vector<std::shared_ptr<UI::LoadingScreenPicture>> m_Pictures;        ///< pool, reused when unshared
        std::shared_ptr<const UI::LoadingScreenPicture>        m_Newest;          ///< the newest converted
        std::size_t                                            m_NewestMovie = 0; ///< the movie m_Newest shows
        uint64_t                                               m_Revision    = 0; ///< of the last converted
        uint64_t                                               m_PresentedRevision = 0;
        bool m_Returned = false; ///< the last Beat gave a picture
        uint64_t m_PresentedCount = 0;   ///< pictures NotifyPresented counted
        uint64_t m_PassedOver     = 0;   ///< decoded pictures the conversion never took (serial gaps)
        double   m_PlayedMsBefore = 0.0; ///< the movies left so far (CountPlayed)

        // The conversion crew: parked on m_ConvertWake until m_ConvertGeneration moves (a conversion is
        // published) or m_ConvertStop. The conversion's fields are written before the generation moves under
        // m_ConvertLock and read after it; a band's end is Conversion::BandsLeft.
        std::mutex                      m_ConvertLock;
        std::condition_variable         m_ConvertWake;
        uint64_t                        m_ConvertGeneration = 0;
        bool                            m_ConvertStop       = false;
        std::array<std::thread, kBands> m_Converters;

        // Any thread's.
        std::atomic<bool>                    m_SkipRequested{ false };
        std::atomic<bool>                    m_ContentReady{ false };
        std::atomic<bool>                    m_Finished{ false };
        std::atomic<Core::StartupClock::rep> m_FirstPresentedAt{ 0 };
        std::atomic<Core::StartupClock::rep> m_FinishedAt{ 0 };
        mutable std::mutex                   m_StatsLock;
        Core::LoadingMovieStats              m_Stats; ///< under m_StatsLock: the last published snapshot
    };
} // namespace Desert::Media
