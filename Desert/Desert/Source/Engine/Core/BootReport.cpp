#include <Engine/Core/BootReport.hpp>

#include <Common/Core/Core.hpp>

#include <fstream>
#include <system_error>

namespace Desert::Core
{
    namespace
    {
        // A value is one token: the report is read line by line as key=value, so whitespace inside a name
        // (a step label, a pipeline's debug name) becomes '_' and a line break can never split an entry.
        [[nodiscard]] std::string Token( const std::string& text )
        {
            std::string token = text;
            for ( char& c : token )
            {
                if ( c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '=' )
                    c = '_';
            }
            return token;
        }

        [[nodiscard]] std::string Milliseconds( const double ms )
        {
            return fmt::format( "{:.1f}", ms );
        }
    } // namespace

    Common::BoolResultStr WriteBootReport( const std::filesystem::path& file, const BootReport& report )
    {
        // The values in kBootReportKeys order; the array size ties the two together at compile time.
        const std::array<std::string, kBootReportKeys.size()> values = {
             Milliseconds( report.FirstPaintMs ),
             Milliseconds( report.FirstLoadingMs ),
             Milliseconds( report.LoadingLagMs ),
             Milliseconds( report.CoverHandoffMs ),
             Milliseconds( report.FirstGameFrameMs ),
             Milliseconds( report.LongestGapMs ),
             Token( report.LongestGapAt ),
             Milliseconds( report.SlowestPipelineMs ),
             Token( report.SlowestPipeline ),
             std::to_string( report.PipelinesCreated ),
             std::to_string( report.PipelinesCacheHit ),
             Milliseconds( report.TravelLoadingMs ),
             Milliseconds( report.TravelGapMs ),
             Milliseconds( report.TravelFrameMs ),
             Milliseconds( report.MovieStartMs ),
             Milliseconds( report.MovieStartLagMs ),
             Milliseconds( report.MovieEndMs ),
             std::to_string( report.WorldFramesUnderMovie ),
             std::to_string( report.MipRaisesAfterReveal ),
             std::to_string( report.ReadsAfterReveal ),
             std::to_string( report.SyncLoadsAfterReveal ),
             std::to_string( report.MaterialPipelinesAfterReveal ),
             std::to_string( report.MoviePictures ),
             std::to_string( report.MoviePicturesPresented ),
             std::to_string( report.MoviePicturesDropped ),
             Milliseconds( report.MovieOverrunMs ),
             std::to_string( report.MovieAudioUnderruns ),
             Milliseconds( report.MovieAudioSilenceMs ),
             Milliseconds( report.WorldOpenMs ),
             std::to_string( report.WorldFramesUnderCover ),
             Milliseconds( report.LongestSlotWaitMs ) };

        std::string text;
        for ( std::size_t i = 0; i < kBootReportKeys.size(); ++i )
            text += fmt::format( "{}={}\n", kBootReportKeys[i], values[i] );

        std::error_code ec;
        if ( const std::filesystem::path parent = file.parent_path(); !parent.empty() )
        {
            std::filesystem::create_directories( parent, ec );
            if ( ec )
                return Common::MakeFormattedError<bool>( "boot report: cannot create '{}': {}", parent.string(),
                                                         ec.message() );
        }

        // Written beside the target and renamed over it, so a reader never sees half a report.
        std::filesystem::path temp = file;
        temp += ".tmp";
        {
            std::ofstream out( temp, std::ios::binary | std::ios::trunc );
            if ( !out )
                return Common::MakeFormattedError<bool>( "boot report: cannot open '{}' for writing",
                                                         temp.string() );
            out << text;
            out.flush();
            if ( !out )
                return Common::MakeFormattedError<bool>( "boot report: writing '{}' failed", temp.string() );
        }

        std::filesystem::rename( temp, file, ec );
        if ( ec )
        {
            std::error_code ignored;
            std::filesystem::remove( temp, ignored );
            return Common::MakeFormattedError<bool>( "boot report: cannot move '{}' to '{}': {}", temp.string(),
                                                     file.string(), ec.message() );
        }
        return BOOLSUCCESS;
    }
} // namespace Desert::Core
