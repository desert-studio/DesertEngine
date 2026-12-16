#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

// THE TRANSITION GIVES BACK BEFORE IT CREATES (MEM-BUDGET4 D1, D3; UE: FlushRenderingCommands, then the pending
// deletes flushed). A state change of a view - its world released, its lighting methods switched - drops what the
// new state does not read. Through the deferred deletion queue those objects stayed resident framesInFlight frames
// more, while the frames of the new state already made their own: old and new lived together on every transition
// (+715 MB in the rest window, +1059 MB in the path-traced one). Released through here, they are destroyed before
// the caller's next frame creates anything.

namespace Desert::Graphic
{
    // What one ReleaseUnreadNow did, for the caller's one log line.
    struct UnreadRelease
    {
        std::size_t Destroyed  = 0; // deferred destructions run by the drain (both queues)
        uint64_t    OwedBefore = 0; // bytes queued for deferred destruction before the release
        uint64_t    OwedAfter  = 0; // ...after the drain: what the current frame queued elsewhere, kept for it
    };

    // Waits for the device to idle (the submit thread drained first), runs @p release on the calling thread, then
    // destroys - on the submit thread, in queue order - every deferred destruction queued before the current
    // frame, and everything @p release queued, until a pass finds nothing. THE CALLER'S PROOF: what @p release
    // drops is read by no recording of the current frame (a view's own resources, released in its BeginScene
    // before it records, or between frames). What other code queued in the current frame stays for the per-frame
    // drain: another view of this frame may have recorded with it. Game thread, the render task joined
    // (RenderTask::JoinOnGameThread); never inside a job. Defined by the device's allocator
    // (API/Vulkan/VulkanAllocator.cpp), the one place that sees it - the seam MemoryReadout.hpp uses; it lives in
    // the RHI (RenderCore), which the allocator may include.
    [[nodiscard]] UnreadRelease ReleaseUnreadNow( const std::function<void()>& release );
} // namespace Desert::Graphic
