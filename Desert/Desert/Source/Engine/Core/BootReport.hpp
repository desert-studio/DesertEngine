#pragma once

// RUNTIME-BOOT-SHOW contract, extended by LOADING-SCREEN, LOAD-POPIN and LOAD-ROOT. Committed before any package
// starts; edited by none.
//
// WHAT ONE BOOT COST, as one file a scenario reads. Runtime.exe `--boot-report <file>` (development instruments
// only, like --shot) writes it kWatchAfterRevealMs after the first GAME frame was presented (the after-reveal
// keys count that window; and, with --travel, once the travelled scene's first frame is presented), then the
// --shot run ends as before. DesertCtl `runtime-boot` passes the path, scripts/Dev/frames_metric.py `boot:<field>`
// reads one field (it parses kBootReportKeys from this header).
//
// Format: one `key=value` per line, keys exactly the kBootReportKeys below and in their order, values a decimal
// number (ms or a count) or a single-word name. Moments are milliseconds from the process start (StartupProgress'
// processStart); lags, gaps, waits, overruns and silence are durations in milliseconds.

#include <Common/Core/ResultStr.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Desert::Core
{
    /// How long after the first game frame the report watches for streaming and loads before it is written.
    inline constexpr double kWatchAfterRevealMs = 5000.0;

    struct BootReport
    {
        double      FirstPaintMs      = 0.0; ///< the first platform paint of the window (BootCover, any content)
        double      FirstLoadingMs    = 0.0; ///< the first paint of the AUTHORED screen, cover or Vulkan, earlier wins
        double      LoadingLagMs      = 0.0; ///< FirstLoadingMs - FirstPaintMs: 0 when the first paint is already authored
        double      CoverHandoffMs    = 0.0; ///< the first Vulkan present (the cover is released in that tick)
        double      FirstGameFrameMs  = 0.0; ///< the first present after the content gate opened
        double      LongestGapMs      = 0.0; ///< the longest present gap, cover, presenter (movie included) or host
        std::string LongestGapAt;            ///< its owner and step label, spaces as '_'
        double      SlowestPipelineMs = 0.0; ///< the longest single vkCreate*Pipelines (creation feedback)
        std::string SlowestPipeline;         ///< its debug name, spaces as '_'
        uint32_t    PipelinesCreated  = 0;
        uint32_t    PipelinesCacheHit = 0;   ///< VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT
        double      TravelLoadingMs   = 0.0; ///< --travel: travel start -> first loading-screen present (0 = no travel)
        double      TravelGapMs       = 0.0; ///< --travel: the longest present gap from travel start to its first frame
        double      TravelFrameMs     = 0.0; ///< --travel: travel start -> the travelled scene's first game frame
        // LOAD-POPIN
        double   MovieStartMs                 = 0.0; ///< LoadingMovie::FirstPresentedAt (0 = no movie)
        double   MovieStartLagMs              = 0.0; ///< MovieStartMs - CoverHandoffMs (0 = no movie)
        double   MovieEndMs                   = 0.0; ///< LoadingMovie::FinishedAt (0 = no movie)
        uint64_t WorldFramesUnderMovie        = 0;   ///< world frames submitted while the movie was on screen
        uint64_t MipRaisesAfterReveal         = 0;   ///< ContentCounters::MipRaises over [first game frame, +watch]
        uint64_t ReadsAfterReveal             = 0;   ///< ContentCounters::AssetReads over the same window
        uint64_t SyncLoadsAfterReveal         = 0;   ///< ContentCounters::InFrameSyncLoads over the same window
        uint64_t MaterialPipelinesAfterReveal = 0;   ///< ContentCounters::MaterialPipelines over the same window
        // LOAD-ROOT: the movie's pictures and sound (all 0 = no movie), and where the wait before the world went
        uint64_t MoviePictures          = 0;   ///< LoadingMovieStats::DecodedPictures
        uint64_t MoviePicturesPresented = 0;   ///< LoadingMovieStats::PresentedPictures
        uint64_t MoviePicturesDropped   = 0;   ///< LoadingMovieStats::DroppedPictures
        double   MovieOverrunMs         = 0.0; ///< (MovieEndMs - MovieStartMs) - LoadingMovieStats::PlayedMs, never
                                               ///< below 0: how long the movie stood still while it was on screen
        uint64_t MovieAudioUnderruns    = 0;   ///< LoadingMovieStats::AudioUnderruns
        double   MovieAudioSilenceMs    = 0.0; ///< LoadingMovieStats::AudioSilenceMs
        double   WorldOpenMs            = 0.0; ///< the boot step that begins the world finished: from here the host
                                               ///< updates and renders world frames under the cover
        uint64_t WorldFramesUnderCover  = 0;   ///< world frames submitted while the presenter held the screen, movie
                                               ///< or loading screen (WorldFramesUnderMovie is its movie part)
        double   LongestSlotWaitMs      = 0.0; ///< LoadingPresenter::LongestSlotWaitMs
    };

    inline constexpr std::array<std::string_view, 31> kBootReportKeys = {
        "first-paint-ms",          "first-loading-ms",         "loading-lag-ms",
        "cover-handoff-ms",        "first-game-frame-ms",      "longest-gap-ms",
        "longest-gap-at",          "slowest-pipeline-ms",      "slowest-pipeline",
        "pipelines-created",       "pipelines-cache-hit",      "travel-loading-ms",
        "travel-gap-ms",           "travel-frame-ms",          "movie-start-ms",
        "movie-start-lag-ms",      "movie-end-ms",             "world-frames-under-movie",
        "mip-raises-after-reveal", "reads-after-reveal",       "sync-loads-after-reveal",
        "material-pipelines-after-reveal",
        "movie-pictures",          "movie-pictures-presented", "movie-pictures-dropped",
        "movie-overrun-ms",        "movie-audio-underruns",    "movie-audio-silence-ms",
        "world-open-ms",           "world-frames-under-cover", "longest-slot-wait-ms" };

    /// Writes @p report to @p file (temporary file, then rename). The error names the path and the reason.
    [[nodiscard]] Common::BoolResultStr WriteBootReport( const std::filesystem::path& file, const BootReport& report );

} // namespace Desert::Core
