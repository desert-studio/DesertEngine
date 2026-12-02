#pragma once

// A HEADLESS FLIGHT: A CAMERA MOVED ALONG A ROUTE AT A FIXED SPEED (`--flight`).
//
// WHY IT EXISTS. A partitioned world streams cells in and out as the camera moves (WP5b), and the question that
// decides its budget is "which FRAME paid for a cell, and how much worse than its neighbours was that frame".
// This file is the ROUTE: its spec, the pose along it, the frames a flight takes. What each frame cost is the
// play session's frame log (Editor/LevelEditor/FrameLogRecorder.hpp, rows in Editor/Core/FrameLogFormat.hpp),
// the same rows a control-channel flight writes.
//
// PURE, and deliberately so: no filesystem, no GPU, no Scene - asserted by Desert/Tests/Editor/FlightRules
// without Vulkan.
//
// UNITS. Positions and distances are centimetres (1 world unit = 1 cm), speed is centimetres per second of
// SIMULATED time: `--play` advances gameplay by a fixed 1/60 s a frame (ShotOptions::PlayStepSeconds), so
// a flight at 1000 cm/s covers 16.67 cm per frame no matter how slow the frame was, and two runs of the
// same flight visit the same positions on the same frame numbers.

#include <Common/Core/ResultStr.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <numbers>
#include <string>
#include <vector>
#include <glm/glm.hpp>

namespace Desert::Editor::Flight
{
    // Frames spent standing still at the route's start before it moves. Pipelines compile, the streamer's
    // start neighbourhood settles and the swapchain warms in these; the frame log's segment opens after them
    // (ShotDirector), because a p99 that measures shader compilation is not a statement about streaming.
    inline constexpr int kWarmupFrames = 120;

    // A circle is flown as a closed polyline of this many chords. The largest distance between chord and
    // arc is r·(1 − cos(π/720)) = 9.5e-6·r — under 1 cm on a 1 km radius — so the route is the circle for
    // every purpose a cell grid of 128 m can notice, and one representation serves all three route kinds.
    inline constexpr int kCircleSegments = 720;

    struct Route
    {
        // At least two points, consecutive points distinct. A closed route returns to Points[0].
        std::vector<glm::vec3> Points;
        bool                   Closed = false;
        // `file:<path>`: the points are read by the caller (it has the disk) and handed to ParseRouteFile.
        std::string FilePath;
        // The text the route was given as, for the report.
        std::string Spec;
    };

    namespace Detail
    {
        inline bool ParseNumber( const std::string& text, double& out )
        {
            if ( text.empty() || ( std::isspace( static_cast<unsigned char>( text.front() ) ) != 0 ) )
                return false;
            char*        end   = nullptr;
            const double value = std::strtod( text.c_str(), &end );
            if ( end != text.c_str() + text.size() || !std::isfinite( value ) )
                return false;
            out = value;
            return true;
        }

        // Exactly @p count comma-separated numbers.
        inline bool ParseNumbers( const std::string& text, std::size_t count, std::vector<double>& out )
        {
            out.clear();
            std::size_t start = 0;
            while ( true )
            {
                const std::size_t comma = text.find( ',', start );
                double            value = 0.0;
                if ( !ParseNumber( text.substr( start, comma - start ), value ) )
                    return false;
                out.push_back( value );
                if ( comma == std::string::npos )
                    break;
                start = comma + 1;
            }
            return out.size() == count;
        }

        inline bool ParsePoint( const std::string& text, glm::vec3& out )
        {
            std::vector<double> xyz;
            if ( !ParseNumbers( text, 3, xyz ) )
                return false;
            out = glm::vec3( static_cast<float>( xyz[0] ), static_cast<float>( xyz[1] ),
                             static_cast<float>( xyz[2] ) );
            return true;
        }

        // A zero-length segment has no direction to look along and no length to divide by.
        inline Common::BoolResultStr CheckPoints( const Route& route )
        {
            if ( route.Points.size() < 2 )
                return Common::MakeError( std::format( "flight route '{}' has {} point(s); it needs two",
                                                       route.Spec, route.Points.size() ) );
            for ( std::size_t i = 1; i < route.Points.size(); ++i )
                if ( route.Points[i] == route.Points[i - 1] )
                    return Common::MakeError( std::format(
                         "flight route '{}': points {} and {} are the same place", route.Spec, i, i + 1 ) );
            return Common::MakeSuccess( true );
        }
    } // namespace Detail

    // `line:x,y,z:x,y,z` — from the first point to the second.
    // `circle:x,y,z:r`   — one lap of radius r around (x,y,z), in the horizontal plane, starting at +X and
    //                      turning towards +Z.
    // `file:<path>`      — a polyline; FilePath is set and Points stay empty until ParseRouteFile.
    [[nodiscard]] inline Common::ResultStr<Route> ParseRouteSpec( const std::string& spec )
    {
        const auto refuse = [&spec]( const std::string& why )
        {
            return Common::MakeError<Route>( "--flight '" + spec + "': " + why +
                                             " (expected line:x,y,z:x,y,z, circle:x,y,z:radius or file:<path>)" );
        };
        Route             route;
        const std::size_t colon = spec.find( ':' );
        if ( colon == std::string::npos )
            return refuse( "no route kind" );
        route.Spec              = spec;
        const std::string kind  = spec.substr( 0, colon );
        const std::string rest  = spec.substr( colon + 1 );
        const std::size_t split = rest.find( ':' );
        if ( kind == "file" )
        {
            if ( rest.empty() )
                return refuse( "no file named" );
            route.FilePath = rest;
            return Common::MakeSuccess( std::move( route ) );
        }
        if ( kind != "line" && kind != "circle" )
            return refuse( "unknown route kind '" + kind + "'" );
        if ( split == std::string::npos || rest.find( ':', split + 1 ) != std::string::npos )
            return refuse( "a " + kind + " takes exactly two ':'-separated parts" );
        glm::vec3 first{};
        if ( !Detail::ParsePoint( rest.substr( 0, split ), first ) )
            return refuse( "'" + rest.substr( 0, split ) + "' is not a point" );
        if ( kind == "line" )
        {
            glm::vec3 second{};
            if ( !Detail::ParsePoint( rest.substr( split + 1 ), second ) )
                return refuse( "'" + rest.substr( split + 1 ) + "' is not a point" );
            route.Points = { first, second };
        }
        else
        {
            double radius = 0.0;
            if ( !Detail::ParseNumber( rest.substr( split + 1 ), radius ) || radius <= 0.0 )
                return refuse( "'" + rest.substr( split + 1 ) + "' is not a positive radius" );
            route.Closed = true;
            for ( int i = 0; i < kCircleSegments; ++i )
            {
                const double angle = 2.0 * std::numbers::pi * static_cast<double>( i ) / kCircleSegments;
                route.Points.push_back( first + glm::vec3( static_cast<float>( radius * std::cos( angle ) ), 0.0f,
                                                           static_cast<float>( radius * std::sin( angle ) ) ) );
            }
        }
        if ( auto checked = Detail::CheckPoints( route ); !checked )
            return Common::MakeError<Route>( checked.GetError() );
        return Common::MakeSuccess( std::move( route ) );
    }

    // One point `x,y,z` per line; blank lines and lines starting with '#' are skipped. Open unless the last
    // point repeats the first, which is how a file says "and back to the start" without a separate flag.
    [[nodiscard]] inline Common::ResultStr<Route> ParseRouteFile( Route route, const std::string& text )
    {
        route.Points.clear();
        std::size_t start = 0;
        int         line  = 0;
        while ( start <= text.size() )
        {
            std::size_t end = text.find( '\n', start );
            if ( end == std::string::npos )
                end = text.size();
            std::string row = text.substr( start, end - start );
            ++line;
            start = end + 1;
            if ( !row.empty() && row.back() == '\r' )
                row.pop_back();
            if ( row.empty() || row.front() == '#' )
                continue;
            glm::vec3 point{};
            if ( !Detail::ParsePoint( row, point ) )
                return Common::MakeError<Route>( std::format( "flight route file '{}', line {}: '{}' is not x,y,z",
                                                              route.FilePath, line, row ) );
            route.Points.push_back( point );
        }
        if ( route.Points.size() > 2 && route.Points.back() == route.Points.front() )
        {
            route.Points.pop_back();
            route.Closed = true;
        }
        if ( auto checked = Detail::CheckPoints( route ); !checked )
            return Common::MakeError<Route>( checked.GetError() );
        return Common::MakeSuccess( std::move( route ) );
    }

    [[nodiscard]] inline std::size_t SegmentCount( const Route& route )
    {
        return route.Closed ? route.Points.size() : route.Points.size() - 1;
    }

    [[nodiscard]] inline double RouteLength( const Route& route )
    {
        double length = 0.0;
        for ( std::size_t s = 0; s < SegmentCount( route ); ++s )
            length += glm::length( glm::dvec3( route.Points[( s + 1 ) % route.Points.size()] ) -
                                   glm::dvec3( route.Points[s] ) );
        return length;
    }

    struct Pose
    {
        glm::vec3 Position{ 0.0f };
        glm::vec3 Forward{ 0.0f, 0.0f, -1.0f }; // unit, along the segment being flown
    };

    // The pose @p distance centimetres along the route, clamped to its ends: before the start is the start
    // (the warm-up stands there), past the end is the end.
    [[nodiscard]] inline Pose PoseAt( const Route& route, double distance )
    {
        const std::size_t segments = SegmentCount( route );
        double            left     = std::max( distance, 0.0 );
        for ( std::size_t s = 0; s < segments; ++s )
        {
            const glm::dvec3 a( route.Points[s] );
            const glm::dvec3 b( route.Points[( s + 1 ) % route.Points.size()] );
            const double     length = glm::length( b - a );
            if ( left <= length || s + 1 == segments )
            {
                const double t = std::min( left / length, 1.0 );
                return Pose{ glm::vec3( a + ( b - a ) * t ), glm::vec3( glm::normalize( b - a ) ) };
            }
            left -= length;
        }
        return Pose{ route.Points.front(), glm::vec3( 0.0f, 0.0f, -1.0f ) };
    }

    // How far the flight has gone on counted frame @p frame (0-based): nothing during the warm-up, then
    // one simulated step per frame.
    [[nodiscard]] inline double DistanceAt( int frame, double speedCmPerSecond, double stepSeconds )
    {
        return static_cast<double>( std::max( frame - kWarmupFrames, 0 ) ) * stepSeconds * speedCmPerSecond;
    }

    // Counted frames a flight takes: the warm-up, every frame until the end of the route is reached (the
    // last of them lands on it), and one more — a frame's row is completed only at the start of the NEXT
    // frame (FrameLogRecorder, THE ALIGNMENT), so the frame that ends the process can never be timed and must
    // not be one that carries the route's end.
    [[nodiscard]] inline int FlightFrames( double lengthCm, double speedCmPerSecond, double stepSeconds )
    {
        const double moving = std::ceil( lengthCm / ( speedCmPerSecond * stepSeconds ) );
        return kWarmupFrames + static_cast<int>( moving ) + 1 + 1;
    }
} // namespace Desert::Editor::Flight
