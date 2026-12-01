#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace Desert::Graphic::RDG
{
    // THE SYSTEM A GPU PASS IS BILLED TO (UE DECLARE_GPU_STAT / RDG_GPU_STAT_SCOPE). The render graph stamps every
    // pass added while a GpuStatScope is alive with that scope's stat; the GPU profiler sums the passes' self time
    // per stat into the "GPU per system" table of profile-dump. A pass added outside any scope is Unattributed and
    // shows as its own row, never folded into another system.
    enum class GpuStat : uint8_t
    {
        Unattributed = 0,
        Culling,
        Shadows,
        BasePass,
        GlobalIllumination,
        Reflections,
        Lighting,
        Translucency,
        Atmosphere,
        Clouds,
        Fog,
        Water,
        Foliage,
        Landscape,
        PostProcess,
        AntiAliasing,
        PathTracing,
        Count
    };

    inline constexpr std::array<std::string_view, static_cast<std::size_t>( GpuStat::Count )> kGpuStatNames = {
        "Unattributed", "Culling",    "Shadows", "BasePass", "GlobalIllumination", "Reflections",
        "Lighting",     "Translucency", "Atmosphere", "Clouds", "Fog", "Water", "Foliage", "Landscape",
        "PostProcess",  "AntiAliasing", "PathTracing" };

    [[nodiscard]] constexpr std::string_view GpuStatName( GpuStat stat )
    {
        return kGpuStatNames[static_cast<std::size_t>( stat )];
    }

    // The ambient stat of the recording thread (ResourceAttributionScope's pattern, ResourceLedger.hpp:682-710).
    [[nodiscard]] GpuStat CurrentGpuStat();

    // RAII: the stat of every pass added on this thread while alive; restores the previous one on destruction.
    class GpuStatScope
    {
    public:
        explicit GpuStatScope( GpuStat stat );
        ~GpuStatScope();
        GpuStatScope( const GpuStatScope& )            = delete;
        GpuStatScope& operator=( const GpuStatScope& ) = delete;

    private:
        GpuStat m_Previous;
    };
}
