#pragma once

#include <cstdint>
#include <optional>

// MEM-BUDGET4 contract: the process heap's committed memory and the one way to give its free pages back.
//
// The process allocator is mimalloc (cmake/ThirdParty/Mimalloc.cmake: redirected, so the engine, the vendored
// libraries and the driver's user-mode part all allocate from it). mimalloc returns a thread's free pages to the
// OS only from that thread's own allocation path, so a worker that parked after a burst (a scene load, a quality
// switch) keeps what it freed. A trim is an EVENT raised by the owner of the burst, never a per-frame poll:
// the caller's thread collects at once, every job worker collects once before it next parks.
//
// Implemented by package A (Common/Core/Memory/HostHeap.cpp, JobSystem). Called by package D at the two bursts
// the renderer owns (the world's resources released; the lighting method switched). No other caller.

namespace Common
{
    class JobSystem;
}

namespace Common::Memory
{
    /// What the heap holds, read from the address space itself (every private reserve the allocator made),
    /// not from the allocator's per-thread statistics: those are merged only when a thread ends and stood
    /// still for a minute while the arenas moved by 400 MB (MEM-BUDGET4 D9).
    struct HostHeapCommitted
    {
        uint64_t ReservedBytes  = 0; ///< address space of the allocator's arenas
        uint64_t CommittedBytes = 0; ///< committed pages inside them: what the process peak counts
        uint32_t Arenas         = 0;
    };

    /// The arenas' committed bytes now. nullopt where the process allocator is not mimalloc or the platform
    /// has no region walk; the reader prints that as "unknown", never as zero.
    [[nodiscard]] std::optional<HostHeapCommitted> ReadHostHeapCommitted() noexcept;

    /// Returns the calling thread's free heap pages to the OS now (forced: purges at once, the purge delay
    /// aside). Cheap on a thread that freed nothing. A no-op where the process allocator is not mimalloc.
    void CollectHostHeapOfThisThread() noexcept;

    /// One trim of the whole process heap: collects the calling thread, then has every worker of `jobs`
    /// collect once - a parked worker is woken for it, a running one does it before it next parks. Returns
    /// at once (it does not wait for the workers); the returned number is the trim's serial, which the
    /// memory readout prints beside the committed bytes. Game thread only, never inside a job.
    uint64_t TrimHostHeap( JobSystem& jobs ) noexcept;
} // namespace Common::Memory
