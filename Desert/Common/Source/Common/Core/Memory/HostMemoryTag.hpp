#pragma once

#include <array>
#include <cstdint>
#include <string_view>

// THE HOST MEMORY CENSUS (MEM-BUDGET; UE Low Level Memory Tracker: LLM_SCOPE(tag) on a thread, every allocation
// made under it charged to the tag, "stat LLM" / memreport per tag). The process' one operator new / delete
// replacement (AllocationCounter.cpp) charges every C++ heap allocation to the calling thread's CURRENT tag and
// frees it from the tag it was charged to (the tag travels with the block, so a block freed on another thread or
// under another scope still leaves the right row). A scope is RAII: it sets the thread's tag and restores the
// previous one; scopes nest. A JobSystem task inherits nothing - a loader that hands work to jobs opens its scope
// inside the job body.
//
// What the census cannot see is printed as a remainder, never hidden: the process' private commit minus the
// tagged live bytes minus the device allocations the driver charges to the process (VMA's blocks) = "not tagged"
// (malloc from C libraries, VirtualAlloc arenas, the driver's own CPU memory).
//
// Contract of MEM-BUDGET: written by the architect, edited by no package. Package A implements it
// (AllocationCounter.cpp, HostMemoryTag.cpp); later stages only open scopes.
namespace Common::Memory
{
    // One row of the host census. A new subsystem adds its row here (a contract change, by the architect).
    enum class HostMemoryTag : uint8_t
    {
        Untagged = 0,      // no scope open on the allocating thread
        Boot,              // engine and editor start-up before the first project (EditorStartup.cpp)
        SceneLoad,         // scene file parse, typed records, entity creation (SceneFiles.cpp open)
        Shaders,           // shader asset loads (AsyncAssetLoader by asset type)
        MeshAssets,        // mesh asset loads: CPU vertex / index arrays, LOD chains, clusters
        TextureAssets,     // texture asset loads: file bytes, decoded mips held for upload or streaming
        Materials,         // material asset loads
        OtherAssets,       // every other asset type the loader reads
        Count
    };

    inline constexpr std::size_t kHostMemoryTagCount = static_cast<std::size_t>( HostMemoryTag::Count );

    // The tag's name as the census prints it (one word, no spaces).
    [[nodiscard]] std::string_view HostMemoryTagName( HostMemoryTag tag ) noexcept;

    // RAII: the calling thread's allocations are charged to @p tag until the scope ends. Not copyable, not
    // movable; lives on the stack of the thread whose allocations it tags.
    class HostMemoryScope
    {
    public:
        explicit HostMemoryScope( HostMemoryTag tag ) noexcept;
        ~HostMemoryScope() noexcept;
        HostMemoryScope( const HostMemoryScope& )            = delete;
        HostMemoryScope& operator=( const HostMemoryScope& ) = delete;
        HostMemoryScope( HostMemoryScope&& )                 = delete;
        HostMemoryScope& operator=( HostMemoryScope&& )      = delete;

    private:
        HostMemoryTag m_Previous;
    };

    // The calling thread's current tag (Untagged when no scope is open).
    [[nodiscard]] HostMemoryTag CurrentHostMemoryTag() noexcept;

    struct HostMemoryRow
    {
        uint64_t LiveBytes = 0; // bytes asked for by live allocations charged to the tag
        uint64_t PeakBytes = 0; // the most LiveBytes has been since the process started
        uint64_t LiveCount = 0; // live allocations charged to the tag
    };

    struct HostMemorySnapshot
    {
        std::array<HostMemoryRow, kHostMemoryTagCount> Rows{};
        uint64_t TaggedLiveBytes = 0; // the rows' LiveBytes summed (Untagged included)
    };

    // Every tag's counts, summed over threads. Lock-free, allocation-free; a census reads it, a frame never does.
    [[nodiscard]] HostMemorySnapshot ReadHostMemory() noexcept;
} // namespace Common::Memory
