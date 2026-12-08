#pragma once

// RUNTIME-BOOT-SHOW contract, extended by LOADING-SCREEN. Committed before any package starts; edited by none.
//
// WHAT ONE BOOT COST, as one file a scenario reads. Runtime.exe `--boot-report <file>` (development instruments
// only, like --shot) writes it once the first GAME frame is presented (and, with --travel, once the travelled
// scene's first frame is presented), then the --shot run ends as before. DesertCtl `runtime-boot` passes the path,
// scripts/Dev/frames_metric.py `boot:<field>` reads one field.
//
// Format: one `key=value` per line, keys exactly the kBootReportKeys below, values a decimal number (ms) or a
// single-word name. All times are milliseconds from the process start (StartupProgress' processStart).

#include <Common/Core/ResultStr.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Desert::Core
{
    struct BootReport
    {
        double      FirstPaintMs      = 0.0; ///< the first platform paint of the window (BootCover, any content)
        double      FirstLoadingMs    = 0.0; ///< the first paint of the AUTHORED screen, cover or Vulkan, earlier wins
        double      LoadingLagMs      = 0.0; ///< FirstLoadingMs - FirstPaintMs: 0 when the first paint is already authored
        double      CoverHandoffMs    = 0.0; ///< the first Vulkan present (the cover is released in that tick)
        double      FirstGameFrameMs  = 0.0; ///< the first present after the content gate opened
        double      LongestGapMs      = 0.0; ///< BootCover::LongestPaintGapMs: paints, not main-thread beats
        std::string LongestGapAt;            ///< its step label, spaces as '_'
        double      SlowestPipelineMs = 0.0; ///< the longest single vkCreate*Pipelines (creation feedback)
        std::string SlowestPipeline;         ///< its debug name, spaces as '_'
        uint32_t    PipelinesCreated  = 0;
        uint32_t    PipelinesCacheHit = 0;   ///< VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT
        double      TravelLoadingMs   = 0.0; ///< --travel: travel start -> first loading-screen present (0 = no travel)
        double      TravelGapMs       = 0.0; ///< --travel: the longest present gap from travel start to its first frame
        double      TravelFrameMs     = 0.0; ///< --travel: travel start -> the travelled scene's first game frame
    };

    inline constexpr std::array<std::string_view, 14> kBootReportKeys = {
        "first-paint-ms",      "first-loading-ms",  "loading-lag-ms", "cover-handoff-ms",  "first-game-frame-ms", "longest-gap-ms",
        "longest-gap-at",      "slowest-pipeline-ms", "slowest-pipeline", "pipelines-created",  "pipelines-cache-hit",
        "travel-loading-ms",   "travel-gap-ms",     "travel-frame-ms" };

    /// Writes @p report to @p file (temporary file, then rename). The error names the path and the reason.
    [[nodiscard]] Common::BoolResultStr WriteBootReport( const std::filesystem::path& file, const BootReport& report );

} // namespace Desert::Core
