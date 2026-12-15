#pragma once

// LOAD-POPIN contract. Committed before any package starts; edited by none.
//
// A MOVIE THE LOADING PRESENTER PLAYS (UE FDefaultGameMoviePlayer: the movie streamer is ticked by the loading
// thread, never by the game thread, so a game frame of seconds does not stop the picture). The presenter thread
// calls Beat() once per present period and draws the picture it returns, letterboxed, instead of the loading
// screen, until Finished(). The movie's clock is its sound (MediaAudioOutput); without an audio device the
// steady clock. Decoding stays on the media player's decode thread; the YUV -> RGBA8 conversion, scaled to fit
// the request's target extent, runs on a JobSystem worker. Beat() never waits for either: it returns the newest
// converted picture whose presentation time has come.
//
// RULES
// - Beat() and NotifyPresented() are called by the presenter thread only. The movie is the media player's owner
//   thread from its first Beat() on (MediaPlayer::Tick runs inside Beat()).
// - RequestSkip(), NotifyContentReady() and the readers are callable from any thread.
// - Without WaitForCompletion, NotifyContentReady() ends the sequence at the next Beat() (UE
//   bAutoCompleteWhenLoadingCompletes = !bWaitForMoviesToComplete); with it, the sequence plays to its end.
// - A movie that fails to open is logged with its path and skipped; a sequence with none playable is Finished()
//   at its first Beat().
// - One picture in flight per conversion; a conversion not done by the next presentation time is dropped and
//   counted, never queued.

#include <Engine/Core/StartupProgress.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace Desert::Core
{
    struct LoadingMovieRequest
    {
        std::vector<std::filesystem::path> Movies;            ///< play order, absolute (resolved by the host)
        bool                               Skippable         = true;
        bool                               WaitForCompletion = true;
        uint32_t                           TargetWidth       = 0; ///< the swap chain extent the picture is fit to
        uint32_t                           TargetHeight      = 0;
    };

    class LoadingMovie
    {
    public:
        virtual ~LoadingMovie() = default;

        /// Presenter thread, once per present: advances playback to the movie clock and returns the newest
        /// converted picture due now (null before the first one is converted). Never blocks.
        [[nodiscard]] virtual std::shared_ptr<const UI::LoadingScreenPicture> Beat() = 0;
        /// Presenter thread: the picture the last Beat() returned is on screen.
        virtual void NotifyPresented() = 0;

        /// Any thread: the player pressed a key or a button. Ignored unless the request was Skippable.
        virtual void RequestSkip() = 0;
        /// Any thread: the world behind the movie is resident (the content gate opened).
        virtual void NotifyContentReady() = 0;

        [[nodiscard]] virtual bool Finished() const = 0;
        /// The first presented picture of the sequence; a default time_point until then.
        [[nodiscard]] virtual StartupClock::time_point FirstPresentedAt() const = 0;
        /// The Beat() that found the sequence over; a default time_point until then.
        [[nodiscard]] virtual StartupClock::time_point FinishedAt() const = 0;
        [[nodiscard]] virtual uint64_t PresentedPictures() const = 0;
        [[nodiscard]] virtual uint64_t DroppedPictures() const   = 0;
    };

    /// Opens the sequence (Media::StartupMovieFeed). Main thread. The audio device is opened here
    /// (Audio::AudioEngine::HasDevice) if the machine has one. Errors: an empty list, a zero target extent.
    [[nodiscard]] Common::ResultStr<std::shared_ptr<LoadingMovie>> CreateStartupMovie( LoadingMovieRequest request );
} // namespace Desert::Core
