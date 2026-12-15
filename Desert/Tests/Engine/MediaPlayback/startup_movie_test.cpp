// StartupMovieFeed - the launch sequence the loading presenter plays (UE's FDefaultGameMoviePlayer) against the
// suite's two clips: the order the project lists, the skip, a missing movie, the clock that starts at the first
// presented picture, and the world's readiness ending the sequence. No GPU and no audio device: the test is the
// presenter thread, driving BeatAt with its own clock (SetBlockOnTime: faster than real time); the pictures are
// converted by the JobSystem's workers.

#include <Engine/Media/StartupMovieFeed.hpp>

#include <Common/Core/JobSystem.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace Desert;
using namespace Desert::Media;

namespace
{
    const std::filesystem::path kRed     = DESERT_MEDIA_TEST_CLIP;    // 320x180, 1 s
    const std::filesystem::path kPattern = DESERT_MEDIA_PATTERN_CLIP; // 1920x1080, 5 s

    constexpr auto kStep = std::chrono::microseconds( 16667 ); // one beat at 60 Hz

    std::unique_ptr<StartupMovieFeed> MakeFeed( std::vector<std::filesystem::path> movies, bool skippable = true,
                                                bool waitForCompletion = true )
    {
        Core::LoadingMovieRequest request;
        request.Movies            = std::move( movies );
        request.Skippable         = skippable;
        request.WaitForCompletion = waitForCompletion;
        request.TargetWidth       = 640;
        request.TargetHeight      = 360;
        auto feed = std::make_unique<StartupMovieFeed>( std::move( request ), nullptr, Common::JobSystem::Get() );
        feed->SetBlockOnTime( true ); // the test's clock runs faster than real time
        return feed;
    }

    // Beats on the same instant until the current movie's first picture is converted and presented: its clock
    // runs from here. False when none came within two seconds of real time.
    bool ShowFirstPicture( StartupMovieFeed& feed, const Core::StartupClock::time_point now )
    {
        for ( int i = 0; i < 2000 && !feed.Finished(); ++i )
        {
            if ( feed.BeatAt( now ) )
                feed.NotifyPresented();
            if ( feed.Player().GetState() == MediaPlayerState::Playing )
                return true;
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        return false;
    }

    // The presenter's loop for @p seconds of beats: each picture returned is presented, and a movie that opened
    // meanwhile is waited onto the screen.
    void BeatFor( StartupMovieFeed& feed, Core::StartupClock::time_point& now, const double seconds )
    {
        const auto end = now + std::chrono::duration_cast<Core::StartupClock::duration>(
                                    std::chrono::duration<double>( seconds ) );
        while ( now < end && !feed.Finished() )
        {
            now += kStep;
            if ( feed.BeatAt( now ) )
                feed.NotifyPresented();
            if ( !feed.Finished() && feed.Player().GetState() == MediaPlayerState::Stopped )
                ASSERT_TRUE( ShowFirstPicture( feed, now ) ) << "the next movie's first picture never converted";
        }
    }
} // namespace

TEST( MediaPlayback, StartupMoviesPlayInTheListedOrderAndFinishAfterTheLast )
{
    auto                           feed = MakeFeed( { kRed, kPattern } );
    Core::StartupClock::time_point now  = Core::StartupClock::now();
    ASSERT_TRUE( ShowFirstPicture( *feed, now ) );
    ASSERT_FALSE( feed->Finished() );
    EXPECT_EQ( feed->CurrentIndex(), 0u );
    EXPECT_EQ( feed->Player().GetVideoWidth(), 320u );
    EXPECT_NE( feed->FirstPresentedAt(), Core::StartupClock::time_point{} );

    BeatFor( *feed, now, 0.5 ); // half of the first: still on it
    EXPECT_EQ( feed->CurrentIndex(), 0u );

    BeatFor( *feed, now, 1.0 ); // past its end: the second one plays, from its start
    ASSERT_EQ( feed->CurrentIndex(), 1u );
    EXPECT_EQ( feed->Player().GetVideoWidth(), 1920u );
    EXPECT_LT( feed->Player().GetTime(), 1.0 );

    BeatFor( *feed, now, 5.5 ); // and past the last: the sequence is over, the player closed
    EXPECT_TRUE( feed->Finished() );
    EXPECT_EQ( feed->CurrentIndex(), 2u );
    EXPECT_EQ( feed->Player().GetState(), MediaPlayerState::Closed );
    EXPECT_NE( feed->FinishedAt(), Core::StartupClock::time_point{} );
    EXPECT_GT( feed->PresentedPictures(), 0u );
    EXPECT_EQ( feed->BeatAt( now + kStep ), nullptr ) << "a finished sequence has no picture";
}

TEST( MediaPlayback, StartupMovieSkipMovesToTheNextOnlyWhenSkippableAndShown )
{
    auto                           skippable = MakeFeed( { kPattern, kRed } );
    Core::StartupClock::time_point now       = Core::StartupClock::now();
    ASSERT_TRUE( ShowFirstPicture( *skippable, now ) );
    skippable->RequestSkip();
    now += kStep;
    (void)skippable->BeatAt( now );
    EXPECT_EQ( skippable->CurrentIndex(), 1u );
    EXPECT_EQ( skippable->Player().GetVideoWidth(), 320u );

    // A press before the next movie's picture is on screen is not a skip of it (MEDIA-5).
    skippable->RequestSkip();
    now += kStep;
    (void)skippable->BeatAt( now );
    EXPECT_EQ( skippable->CurrentIndex(), 1u );

    ASSERT_TRUE( ShowFirstPicture( *skippable, now ) );
    skippable->RequestSkip();
    now += kStep;
    (void)skippable->BeatAt( now );
    EXPECT_TRUE( skippable->Finished() );

    auto unskippable = MakeFeed( { kRed, kRed }, false );
    ASSERT_TRUE( ShowFirstPicture( *unskippable, now ) );
    unskippable->RequestSkip();
    now += kStep;
    (void)unskippable->BeatAt( now );
    EXPECT_EQ( unskippable->CurrentIndex(), 0u );
    EXPECT_EQ( unskippable->Player().GetState(), MediaPlayerState::Playing );
}

TEST( MediaPlayback, StartupMovieThatDoesNotOpenIsPassedOver )
{
    const std::filesystem::path    missing = kRed.parent_path() / "no_such_startup_movie.webm";
    auto                           movies  = MakeFeed( { missing, kRed, missing } );
    Core::StartupClock::time_point now     = Core::StartupClock::now();
    EXPECT_EQ( movies->CurrentIndex(), 1u ); // the first one that opens plays
    ASSERT_TRUE( ShowFirstPicture( *movies, now ) );
    BeatFor( *movies, now, 1.5 ); // the red clip ends, the last one is missing too: over
    EXPECT_TRUE( movies->Finished() );

    auto none = MakeFeed( { missing } );
    EXPECT_FALSE( none->Finished() ) << "the sequence is over at its first beat, not before";
    EXPECT_EQ( none->BeatAt( now ), nullptr );
    EXPECT_TRUE( none->Finished() );

    // The factory refuses a request with nothing to play or nowhere to fit it.
    EXPECT_FALSE( Core::CreateStartupMovie( Core::LoadingMovieRequest{} ).IsSuccess() );
    Core::LoadingMovieRequest noExtent;
    noExtent.Movies = { kRed };
    EXPECT_FALSE( Core::CreateStartupMovie( noExtent ).IsSuccess() );
}

// The clock starts with the first PRESENTED picture, not at the open: beats before it are not time the movie
// played unseen.
TEST( MediaPlayback, StartupMovieClockStartsAtTheFirstPresentedPicture )
{
    auto                           feed = MakeFeed( { kRed, kPattern } );
    Core::StartupClock::time_point now  = Core::StartupClock::now();
    ASSERT_FALSE( feed->Finished() );
    EXPECT_EQ( feed->Player().GetState(), MediaPlayerState::Stopped ); // on its first frame, paused
    for ( int i = 0; i < 120; ++i ) // two seconds of beats whose pictures are never presented
    {
        now += kStep;
        (void)feed->BeatAt( now );
    }
    EXPECT_EQ( feed->CurrentIndex(), 0u );
    EXPECT_EQ( feed->Player().GetTime(), 0.0 );
    EXPECT_EQ( feed->FirstPresentedAt(), Core::StartupClock::time_point{} );

    ASSERT_TRUE( ShowFirstPicture( *feed, now ) );
    now += std::chrono::milliseconds( 250 );
    (void)feed->BeatAt( now );
    EXPECT_NEAR( feed->Player().GetTime(), 0.25, 1e-6 );

    // The next movie waits for ITS first presented picture as well.
    for ( int i = 0; i < 120 && feed->CurrentIndex() == 0; ++i )
    {
        now += kStep;
        (void)feed->BeatAt( now );
    }
    ASSERT_EQ( feed->CurrentIndex(), 1u );
    EXPECT_EQ( feed->Player().GetState(), MediaPlayerState::Stopped );
    now += std::chrono::milliseconds( 250 );
    (void)feed->BeatAt( now );
    EXPECT_EQ( feed->Player().GetTime(), 0.0 );
    ASSERT_TRUE( ShowFirstPicture( *feed, now ) );
}

TEST( MediaPlayback, StartupMoviesEndWithTheLoadOnlyWhenNotWaitingForCompletion )
{
    auto                           waiting = MakeFeed( { kRed, kRed }, true, true );
    Core::StartupClock::time_point now     = Core::StartupClock::now();
    ASSERT_TRUE( ShowFirstPicture( *waiting, now ) );
    waiting->NotifyContentReady();
    now += kStep;
    (void)waiting->BeatAt( now );
    EXPECT_FALSE( waiting->Finished() );
    EXPECT_EQ( waiting->CurrentIndex(), 0u );
    BeatFor( *waiting, now, 2.5 ); // both play to their ends regardless
    EXPECT_TRUE( waiting->Finished() );

    auto notWaiting = MakeFeed( { kRed, kRed }, true, false );
    ASSERT_TRUE( ShowFirstPicture( *notWaiting, now ) );
    BeatFor( *notWaiting, now, 0.25 );
    EXPECT_FALSE( notWaiting->Finished() ); // the world is not ready yet: the movie plays on
    notWaiting->NotifyContentReady();
    now += kStep;
    (void)notWaiting->BeatAt( now );
    EXPECT_TRUE( notWaiting->Finished() );
    EXPECT_EQ( notWaiting->Player().GetState(), MediaPlayerState::Closed );
}
