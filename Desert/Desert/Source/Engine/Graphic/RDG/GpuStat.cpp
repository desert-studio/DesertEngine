#include <Engine/Graphic/RDG/GpuStat.hpp>

#include <Common/Core/Profiler.hpp>

namespace Desert::Graphic::RDG
{
    // The profiler's per-system table is sized by Common (which cannot name this enum): every stat must fit it,
    // and the sentinel that bills a row to no system must not collide with one.
    static_assert( static_cast<std::size_t>( GpuStat::Count ) <= Common::Profiling::kMaxGpuStats,
                   "GpuStat outgrew Common::Profiling::kMaxGpuStats" );
    static_assert( static_cast<uint8_t>( GpuStat::Unattributed ) == Common::Profiling::kGpuStatUnattributed,
                   "GpuStat::Unattributed is the profiler's 'no stat of its own' value" );

    namespace
    {
        // The recording thread's ambient stat. Read only through CurrentGpuStat, so no other module ever touches
        // a thread_local of this library (a DLL's thread_local is not addressable across the boundary anyway).
        thread_local GpuStat t_CurrentGpuStat = GpuStat::Unattributed;
    } // namespace

    GpuStat CurrentGpuStat()
    {
        return t_CurrentGpuStat;
    }

    GpuStatScope::GpuStatScope( const GpuStat stat ) : m_Previous( t_CurrentGpuStat )
    {
        t_CurrentGpuStat = stat;
    }

    GpuStatScope::~GpuStatScope()
    {
        t_CurrentGpuStat = m_Previous;
    }
} // namespace Desert::Graphic::RDG
