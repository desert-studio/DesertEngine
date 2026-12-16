// The flight instrument's decisions (Editor/Core/FlightRules.hpp), without Vulkan: the route and the pose
// along it, how many frames a flight takes — and the command line that arms it. The per-frame rows, their
// statistics and the CSV are the frame log's (Editor/Core/FrameLogFormat.hpp).

#include <gtest/gtest.h>

#include <Editor/Core/CommandLine.hpp>
#include <Editor/Core/FlightRules.hpp>

#include <cmath>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

using namespace Desert::Editor;

namespace
{
    constexpr double kStep = 1.0 / 60.0;

    ::Common::ResultStr<CommandLineOptions> Parse( const std::string& line )
    {
        std::istringstream       words( line );
        std::vector<std::string> args;
        for ( std::string word; words >> word; )
            args.push_back( word );
        return ParseCommandLine( args );
    }
} // namespace

// ── Routes ─────────────────────────────────────────────────────────────────────────────────────────────

TEST( FlightRules, ALineIsItsTwoPointsAndACircleIsOneLapOfItsRadius )
{
    const auto line = Flight::ParseRouteSpec( "line:0,200,0:30000,200,40000" );
    ASSERT_TRUE( line.IsSuccess() ) << line.GetError();
    EXPECT_FALSE( line.GetValue().Closed );
    EXPECT_DOUBLE_EQ( Flight::RouteLength( line.GetValue() ), 50000.0 );

    const auto circle = Flight::ParseRouteSpec( "circle:1000,300,-500:25600" );
    ASSERT_TRUE( circle.IsSuccess() ) << circle.GetError();
    EXPECT_TRUE( circle.GetValue().Closed );
    const double lap = 2.0 * std::numbers::pi * 25600.0;
    EXPECT_NEAR( Flight::RouteLength( circle.GetValue() ), lap, lap * 1e-5 );
    // Starts at +X of the centre, at the centre's height, and turns towards +Z.
    const auto start = Flight::PoseAt( circle.GetValue(), 0.0 );
    EXPECT_NEAR( start.Position.x, 1000.0f + 25600.0f, 0.01f );
    EXPECT_FLOAT_EQ( start.Position.y, 300.0f );
    EXPECT_GT( start.Forward.z, 0.99f );
}

TEST( FlightRules, AMalformedRouteIsRefusedWithItsText )
{
    for ( const char* bad : { "line:0,0,0", "line:0,0,0:1,1", "line:0,0,0:0,0,0", "circle:0,0,0:-5",
                              "circle:0,0,0", "spiral:0,0,0:1", "file:", "0,0,0" } )
    {
        const auto route = Flight::ParseRouteSpec( bad );
        ASSERT_FALSE( route.IsSuccess() ) << bad;
        EXPECT_NE( route.GetError().find( bad ), std::string::npos ) << route.GetError();
    }
}

TEST( FlightRules, AFileRouteSkipsCommentsClosesOnARepeatedStartAndNamesABadLine )
{
    const auto spec = Flight::ParseRouteSpec( "file:route.txt" );
    ASSERT_TRUE( spec.IsSuccess() );
    EXPECT_EQ( spec.GetValue().FilePath, "route.txt" );
    EXPECT_TRUE( spec.GetValue().Points.empty() );

    const auto open = Flight::ParseRouteFile( spec.GetValue(), "# a corner\n0,0,0\n\n100,0,0\r\n100,0,100\n" );
    ASSERT_TRUE( open.IsSuccess() ) << open.GetError();
    EXPECT_FALSE( open.GetValue().Closed );
    EXPECT_DOUBLE_EQ( Flight::RouteLength( open.GetValue() ), 200.0 );

    const auto closed = Flight::ParseRouteFile( spec.GetValue(), "0,0,0\n100,0,0\n100,0,100\n0,0,0\n" );
    ASSERT_TRUE( closed.IsSuccess() ) << closed.GetError();
    EXPECT_TRUE( closed.GetValue().Closed );
    EXPECT_EQ( closed.GetValue().Points.size(), 3u );
    EXPECT_NEAR( Flight::RouteLength( closed.GetValue() ), 200.0 + std::sqrt( 2.0 ) * 100.0, 1e-9 );

    const auto bad = Flight::ParseRouteFile( spec.GetValue(), "0,0,0\n# ok\n1,2\n" );
    ASSERT_FALSE( bad.IsSuccess() );
    EXPECT_NE( bad.GetError().find( "line 3" ), std::string::npos ) << bad.GetError();
}

TEST( FlightRules, ThePoseWalksTheSegmentsAndIsClampedToTheEnds )
{
    const auto spec   = Flight::ParseRouteSpec( "file:r" );
    const auto parsed = Flight::ParseRouteFile( spec.GetValue(), "0,0,0\n100,0,0\n100,0,50\n" );
    ASSERT_TRUE( parsed.IsSuccess() ) << parsed.GetError();
    const Flight::Route& route  = parsed.GetValue();
    const auto           before = Flight::PoseAt( route, -10.0 );
    EXPECT_EQ( before.Position, glm::vec3( 0.0f ) );
    const auto first = Flight::PoseAt( route, 40.0 );
    EXPECT_EQ( first.Position, glm::vec3( 40.0f, 0.0f, 0.0f ) );
    EXPECT_EQ( first.Forward, glm::vec3( 1.0f, 0.0f, 0.0f ) );
    const auto second = Flight::PoseAt( route, 125.0 );
    EXPECT_EQ( second.Position, glm::vec3( 100.0f, 0.0f, 25.0f ) );
    EXPECT_EQ( second.Forward, glm::vec3( 0.0f, 0.0f, 1.0f ) );
    const auto after = Flight::PoseAt( route, 1e6 );
    EXPECT_EQ( after.Position, glm::vec3( 100.0f, 0.0f, 50.0f ) );
}

// ── Frames ─────────────────────────────────────────────────────────────────────────────────────────────

// 10 m at 10 m/s is one second = 60 moving steps; the frame after the warm-up that has gone 60 steps is on
// the end, and one more frame exists only so that one can be timed.
TEST( FlightRules, AFlightIsTheWarmUpThenEveryStepToTheEndThenOneFrameToTimeTheLast )
{
    EXPECT_EQ( Flight::FlightFrames( 1000.0, 1000.0, kStep ), Flight::kWarmupFrames + 60 + 2 );
    EXPECT_DOUBLE_EQ( Flight::DistanceAt( 0, 1000.0, kStep ), 0.0 );
    EXPECT_DOUBLE_EQ( Flight::DistanceAt( Flight::kWarmupFrames - 1, 1000.0, kStep ), 0.0 );
    EXPECT_NEAR( Flight::DistanceAt( Flight::kWarmupFrames + 60, 1000.0, kStep ), 1000.0, 1e-9 );
    // A length that is not a whole number of steps rounds UP: the flight reaches the end, not short of it.
    EXPECT_EQ( Flight::FlightFrames( 1001.0, 1000.0, kStep ), Flight::kWarmupFrames + 61 + 2 );
}

// ── The command line ───────────────────────────────────────────────────────────────────────────────────

TEST( FlightRules, TheCommandLineArmsALineFlightAndSetsTheFrameCount )
{
    const auto parsed = Parse( "--play --flight line:0,200,0:1000,200,0 --flight-speed 1000 --flight-csv f.csv" );
    ASSERT_TRUE( parsed.IsSuccess() ) << parsed.GetError();
    const ShotOptions& shot = parsed.GetValue().Shot;
    EXPECT_TRUE( shot.Active() );
    EXPECT_TRUE( shot.HasCamera );
    EXPECT_EQ( shot.Frames, Flight::kWarmupFrames + 60 + 2 );

    // A file route is armed by the process once it has read the file: the parser cannot count its frames.
    const auto file = Parse( "--play --flight file:r.txt --flight-speed 1000 --flight-csv f.csv" );
    ASSERT_TRUE( file.IsSuccess() ) << file.GetError();
    EXPECT_FALSE( file.GetValue().Shot.HasCamera );
}

TEST( FlightRules, AFlightMissingAPartOrFightingAnotherFlagIsRefused )
{
    const std::string flight = " --flight line:0,200,0:1000,200,0";
    for ( const std::string& bad :
          { std::string( "--flight line:0,200,0:1000,200,0 --flight-speed 1000 --flight-csv f.csv" ), // no --play
            "--play" + flight + " --flight-csv f.csv",                                                // no speed
            "--play" + flight + " --flight-speed 1000",                                               // no CSV
            "--play" + flight + " --flight-speed 0 --flight-csv f.csv",
            "--play" + flight + " --flight-speed 1000 --flight-csv f.csv --camera 0,0,0",
            "--play" + flight + " --flight-speed 1000 --flight-csv f.csv --look-to 0,0,-1",
            "--play" + flight + " --flight-speed 1000 --flight-csv f.csv --shot-frames 90",
            std::string( "--play --flight-speed 1000" ), std::string( "--flight-csv f.csv" ) } )
    {
        EXPECT_FALSE( Parse( bad ).IsSuccess() ) << bad;
    }
}
