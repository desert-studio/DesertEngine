#pragma once

// RUNTIME-BOOT-SHOW contract. Committed before any package starts; edited by none.
//
// WHAT ONE BOOT COST, as one file a scenario reads. Runtime.exe `--boot-report <file>` (development instruments
// only, like --shot) writes it once the first GAME frame is presented, then the --shot run ends as before.
// DesertCtl `runtime-boot` passes the path, scripts/Dev/frames_metric.py `boot:<field>` reads one field.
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
        double      FirstPaintMs       = 0.0; ///< the first platform paint of the boot frame (Window::PaintBootFrame)
        double      FirstLoadingMs     = 0.0; ///< the first Vulkan present of the loading screen
        double      FirstGameFrameMs   = 0.0; ///< the first present after the content gate opened
        double      LongestGapMs       = 0.0; ///< MainThreadGaps::LongestMs over the whole boot
        std::string LongestGapAt;             ///< its step label, spaces as '_'
        double      SlowestPipelineMs  = 0.0; ///< the longest single vkCreate*Pipelines (creation feedback)
        std::string SlowestPipeline;          ///< its debug name, spaces as '_'
        uint32_t    PipelinesCreated   = 0;
        uint32_t    PipelinesCacheHit  = 0;   ///< VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT
    };

    inline constexpr std::array<std::string_view, 9> kBootReportKeys = {
        "first-paint-ms", "first-loading-ms", "first-game-frame-ms", "longest-gap-ms", "longest-gap-at",
        "slowest-pipeline-ms", "slowest-pipeline", "pipelines-created", "pipelines-cache-hit" };

    /// Writes @p report to @p file (temporary file, then rename). The error names the path and the reason.
    [[nodiscard]] Common::BoolResultStr WriteBootReport( const std::filesystem::path& file, const BootReport& report );

    /// The slowest pipeline compile of this process so far and the totals, from VulkanPipeline's creation feedback.
    /// Thread-safe (the compiles finish on workers). Lives in Engine/Graphic/PipelineBuilds.cpp beside the Tracker.
    struct PipelineCompileStats
    {
        double      SlowestMs = 0.0;
        std::string Slowest;
        uint32_t    Created   = 0;
        uint32_t    CacheHit  = 0;
    };
    [[nodiscard]] PipelineCompileStats ReadPipelineCompileStats();
} // namespace Desert::Core
