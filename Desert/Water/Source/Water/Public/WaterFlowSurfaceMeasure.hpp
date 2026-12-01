#pragma once
// WATER-Z0 D4: the measure of the water surface's wholeness - a height outlier of the solved flow, read from the
// flow's CPU mirror (WaterFlowReadback) over the bed it was solved on (WaterShoreField). Pure: no world, no GPU.
#include <Water/Public/WaterFlowSim.hpp>
#include <Water/Public/WaterShoreField.hpp>
#include <glm/glm.hpp>
#include <cstdint>

namespace Desert::Water
{
    /// The worst height outlier of one readback. A texel is an outlier on an axis when its surface (bed + depth)
    /// stands above BOTH wet neighbours on that axis, or below both, by more than 2 x its amplitude: a monotone
    /// step (a fall's lip, a rapid's drop, a bank) is never one. Only wet texels (depth > kFlowDryCm) and wet
    /// neighbours count. The amplitude of a texel: max( presetAmplitudeCm, |velocity|^2 / (2 g), kFlowWetCm ) -
    /// the waves of the body's preset (0 for a river, which has none) or the velocity head, the highest standing
    /// wave a shallow-water flow of that speed raises over an obstacle.
    struct FlowSurfaceMeasure
    {
        float         Ratio     = 0.0f; // max over texels and axes of outlier / (2 x amplitude); <= 1 is whole
        float         OutlierCm = 0.0f; // the outlier of the worst texel, cm (min of its two neighbour steps)
        float         AllowedCm = 0.0f; // its 2 x amplitude, cm
        glm::vec2     WorldXZ{ 0.0f };  // the worst texel's centre, world cm
        std::uint32_t Level     = 0u;   // its level (0 the inner window)
        std::uint32_t WetTexels = 0u;   // texels measured; 0: nothing to measure (Ratio 0)
    };

    /// Measures @p readback over @p shore (the frame's field, the same one the solve read). The levels are
    /// measured where they are the finest: a level-1 texel inside the level-0 window is skipped.
    [[nodiscard]] FlowSurfaceMeasure MeasureFlowSurface( const WaterFlowReadback& readback,
                                                         const WaterShoreField& shore,
                                                         float presetAmplitudeCm ) noexcept;

    /// The dump line the scenario gates read (scripts/Dev/frames_metric.py FRAME_LEVEL "water-spike-ratio"):
    /// "Water surface: spike ratio <Ratio> (outlier <OutlierCm> cm, allowed <AllowedCm> cm at <x>,<z> level <L>,
    /// <WetTexels> wet texels)". One format, written by the profiler dump only.
    inline constexpr const char* kFlowSurfaceDumpPrefix = "Water surface: spike ratio ";
} // namespace Desert::Water
