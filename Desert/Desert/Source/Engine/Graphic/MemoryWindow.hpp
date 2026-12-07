#pragma once

// MEM-BUDGET2 contract. Edited by no package.
//
// THE MEMORY WINDOW: what a run of COUNTED frames held on the device, as a high-water over those frames and a
// split by owner taken while the last of them is still live. It replaces the instant the profile dump used to
// sample (ProfilerWindow.cpp LogMemoryTotals): between two `frames N` steps of a scenario the editor records no
// scene graph, so an instant there reads freed transient heaps (-748 MB) and a streamer in mid re-read (+-380 MB).
//
// Owner of the one live window: MemoryWatch (MemoryReadout.hpp), which already owns the per-frame sample.
//   - Open  : the control service, when a `frames N` step starts (MemoryWatch::OpenWindow).
//   - Sample: Renderer.cpp "Memory: frame sample", every counted frame (allocator bytes, two counters, no walk).
//   - Close : the control service, on the last counted frame, with ONE allocator walk split by MemoryOwnerOf.
//   - Read  : the profile dump prints the last closed window (the lines below); nothing else reads it.
//
// The split is by ALLOCATION NAME. That is where the packages meet: an allocation a package creates or renames
// carries a name that kMemoryOwnerParts maps to its owner, and a package's threshold is its owner's row.
// A value type: no engine includes, no state of its own, usable from a tool.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Desert::Graphic
{
    // The rows of the split. The order is the print order; Other is last and catches every unmatched name.
    enum class MemoryOwner : uint8_t
    {
        Grass,         // grass tile pool segments and the grass buffer pools
        RdgHeaps,      // RDG transient heaps (VulkanRdgTransientAllocator)
        RayTracing,    // TLAS, BLAS, ray-tracing scene rows, path-tracing accumulation and guides
        GlobalIllumination, // surface cache, radiance cache, probe gathers, distance fields
        Shadows,       // virtual shadow map pool and page table, cascades
        Landscape,     // landscape virtual texture, material arrays, dice pool, ray-traced terrain geometry
        Meshes,        // pooled vertex and index buffers
        Textures,      // streamed .detex textures
        ViewTargets,   // attachments, histories and the swapchain
        Other,
        Count
    };

    inline constexpr std::size_t kMemoryOwnerCount = static_cast<std::size_t>( MemoryOwner::Count );

    // The metric key of an owner: the profile dump prints "[Profiler] memory window: <key> <MB> MB" and
    // scripts/Dev/frames_metric.py reads it as profile:mem-<key>-mb.
    inline constexpr std::array<std::string_view, kMemoryOwnerCount> kMemoryOwnerKeys{
         "grass", "rdg-heaps", "ray-tracing", "gi", "shadows", "landscape", "meshes", "textures", "view-targets",
         "other" };

    [[nodiscard]] constexpr std::string_view MemoryOwnerKey( const MemoryOwner owner )
    {
        return kMemoryOwnerKeys[static_cast<std::size_t>( owner )];
    }

    struct MemoryOwnerPart
    {
        std::string_view Part; // a substring of the allocation name
        MemoryOwner      Owner;
    };

    // First match wins, so a longer, more specific part stands above a shorter one it contains
    // ("Landscape BLAS" is the landscape's row only if it stood above "BLAS"; it does not: it is ray tracing).
    inline constexpr std::array kMemoryOwnerParts{
         MemoryOwnerPart{ "Grass", MemoryOwner::Grass },
         MemoryOwnerPart{ "RDG heap", MemoryOwner::RdgHeaps },
         MemoryOwnerPart{ "TLAS", MemoryOwner::RayTracing },
         MemoryOwnerPart{ "BLAS", MemoryOwner::RayTracing },
         MemoryOwnerPart{ "RT ", MemoryOwner::RayTracing },
         MemoryOwnerPart{ "RayTracing", MemoryOwner::RayTracing },
         MemoryOwnerPart{ "PathTracing", MemoryOwner::RayTracing },
         MemoryOwnerPart{ "SurfaceCache", MemoryOwner::GlobalIllumination },
         MemoryOwnerPart{ "RadianceCache", MemoryOwner::GlobalIllumination },
         MemoryOwnerPart{ "ScreenProbe", MemoryOwner::GlobalIllumination },
         MemoryOwnerPart{ "IrradianceField", MemoryOwner::GlobalIllumination },
         MemoryOwnerPart{ "DistanceField", MemoryOwner::GlobalIllumination },
         MemoryOwnerPart{ "VSM.", MemoryOwner::Shadows },
         MemoryOwnerPart{ "Shadow", MemoryOwner::Shadows },
         MemoryOwnerPart{ "Cascade", MemoryOwner::Shadows },
         MemoryOwnerPart{ "Landscape", MemoryOwner::Landscape },
         MemoryOwnerPart{ "Terrain", MemoryOwner::Landscape },
         MemoryOwnerPart{ "landscape material", MemoryOwner::Landscape },
         MemoryOwnerPart{ "VertexBuffer", MemoryOwner::Meshes },
         MemoryOwnerPart{ "IndexBuffer", MemoryOwner::Meshes },
         MemoryOwnerPart{ ".detex", MemoryOwner::Textures },
         MemoryOwnerPart{ "_attachment", MemoryOwner::ViewTargets },
         MemoryOwnerPart{ "GBuffer", MemoryOwner::ViewTargets },
         MemoryOwnerPart{ "History", MemoryOwner::ViewTargets },
         MemoryOwnerPart{ "SwapChain", MemoryOwner::ViewTargets },
         MemoryOwnerPart{ "Swapchain", MemoryOwner::ViewTargets },
    };

    [[nodiscard]] constexpr MemoryOwner MemoryOwnerOf( const std::string_view allocationName )
    {
        for ( const MemoryOwnerPart& part : kMemoryOwnerParts )
            if ( allocationName.find( part.Part ) != std::string_view::npos )
                return part.Owner;
        return MemoryOwner::Other;
    }

    // One window. Bytes everywhere; 0 frames means "no counted frame yet" and the dump prints no window line
    // (never a 0 that reads as "empty").
    struct MemoryWindow
    {
        uint64_t Frames         = 0; // counted frames sampled
        uint64_t AllocatedPeak  = 0; // high-water of the allocator's allocation bytes over the counted frames
        uint64_t BlocksPeak     = 0; // high-water of the allocator's block bytes over the counted frames
        uint64_t AllocatedLast  = 0; // the last counted frame's allocation bytes
        uint64_t OwedPeak       = 0; // high-water of bytes queued for deletion and not yet freed
        bool     Closed         = false;
        // The split of the LAST counted frame, taken by Close while its transients are still placed. Sums to
        // AllocatedLast (Other holds the remainder), so the rows are a partition, not a sample of their own.
        std::array<uint64_t, kMemoryOwnerCount> Owners{};

        constexpr void Sample( const uint64_t allocated, const uint64_t blocks, const uint64_t owed )
        {
            ++Frames;
            AllocatedLast = allocated;
            if ( allocated > AllocatedPeak )
                AllocatedPeak = allocated;
            if ( blocks > BlocksPeak )
                BlocksPeak = blocks;
            if ( owed > OwedPeak )
                OwedPeak = owed;
        }

        // @p owners: bytes by owner of the allocator walk made on the last counted frame; its Other row is
        // replaced by what the rows leave of AllocatedLast, so an allocation with no name is still counted.
        constexpr void Close( const std::array<uint64_t, kMemoryOwnerCount>& owners )
        {
            Owners         = owners;
            uint64_t named = 0;
            for ( std::size_t i = 0; i + 1u < kMemoryOwnerCount; ++i )
                named += Owners[i];
            Owners[kMemoryOwnerCount - 1u] = AllocatedLast > named ? AllocatedLast - named : 0u;
            Closed                         = true;
        }

        [[nodiscard]] constexpr uint64_t Of( const MemoryOwner owner ) const
        {
            return Owners[static_cast<std::size_t>( owner )];
        }
    };

    // The lines the profile dump prints for a closed window, in this order (frames_metric.py keys in brackets):
    //   [Profiler] memory: vma <AllocatedPeak> MB (blocks <BlocksPeak> MB) over <Frames> counted frame(s), last
    //              <AllocatedLast> MB, owed <OwedPeak> MB, process peak ... , host tagged ...   [profile:vma-mb,
    //              profile:blocks-mb, profile:owed-mb, profile:process-peak-mb, profile:host-mb]
    //   [Profiler] memory window: <key> <MB> MB          one per owner                          [profile:mem-<key>-mb]
    //   [Profiler] memory host: <kind> <MB> MB           one per HostRegionKind (ProcessMemory.hpp) [profile:host-<kind>-mb]
} // namespace Desert::Graphic
