#pragma once

#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/ContentCapacity.hpp>

#include <vulkan/vulkan.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

namespace Desert::Graphic::API::Vulkan
{
    /**
     * THE STREAM-IN STAGING SLICES (CPU-STREAM-UPLOAD-RING; UE FRHIResourceUpdateBatcher and the async
     * reallocation of FTexture2DStreamIn; NVIDIA "Vulkan Dos and Don'ts": staging in system memory, few submits;
     * VMA "Recommended usage patterns": AUTO_PREFER_HOST + HOST_ACCESS_SEQUENTIAL_WRITE, so the bytes live in
     * system RAM and never in the small BAR heap).
     *
     * A SLICE IS A BUFFER OF ITS OWN, sized by the content rule (MEM-BUDGET5 D4, Graphic/ContentCapacity.hpp): a
     * persistently mapped host buffer made when a reservation finds no idle slice that holds its bytes, at the
     * request rounded up to whole MiB (no growth step: the bytes are known whole when they are reserved). Every
     * texture upload used to allocate a staging buffer of its own and free it after the GPU (2.1-2.5 ms of main
     * thread for a 5.6 MB texture); a slice is reused by the next reservation it holds, so a streaming burst makes
     * a few buffers and then costs a mutex and a few compares. The cook worker writes the levels into it, so the
     * main thread never touches the bytes. The ring held one 192 MB buffer from the first reservation to the
     * device's teardown, streaming or not; a slice that stood idle kRule.ShrinkFrames frames in a row is released,
     * so a scene at rest holds nothing here.
     *
     * A SLICE'S LEASE. The slice is idle again when the last holder of its lease drops it: the image whose levels
     * it holds (until its last copy is recorded) and every GPU batch that copies out of it (GpuBatch::Retain,
     * dropped only once the batch's submission has reached its value on the upload timeline that the submit thread
     * signals, CommandBufferAllocator::IsComplete). So an idle slice is read by no copy, and releasing it needs no
     * deletion queue.
     *
     * FULL IS A VALUE, NOT A WAIT. kCapacity is the ceiling of the bytes all live slices hold together (the
     * streamer's back pressure), not a buffer size. A reservation that would pass it, after the idle slices too
     * small for it gave their bytes back, answers Full (and counts it); nothing here blocks on the GPU. NeverFits
     * says the bytes are larger than the ceiling, or the slice could not be made, so retrying cannot help: the
     * caller splits the upload by levels (VulkanImage2D::RecordUploadStep).
     */
    class VulkanUploadRing
    {
    public:
        /// The ceiling of the live slices together, in bytes; also the largest one reservation may ask.
        static constexpr uint64_t kCapacity = 192ull * 1024ull * 1024ull;
        /// Every slice starts on this boundary: a multiple of every texel block size (16), of 4 (the copy rule
        /// for any format) and of the optimalBufferCopyOffsetAlignment drivers report (<= 256).
        static constexpr uint64_t kAlignment = 256;
        /// The size rule of a slice: whole MiB of its request, no growth step, released after 120 idle frames
        /// (two seconds at 60 Hz: a streaming burst reuses its slices, a scene at rest gives them back).
        static constexpr ContentCapacityRule kRule{
             .Granule = 1024ull * 1024ull, .GrowthDivisor = 0, .ShrinkFrames = 120, .ReleasesWhenEmpty = true };

        struct Slice
        {
            VkBuffer   Buffer = VK_NULL_HANDLE;
            uint64_t   Offset = 0; // the slice's first byte in Buffer: 0, a slice is a buffer of its own
            uint64_t   Size   = 0;
            std::byte* Mapped = nullptr; // Buffer's mapping at Offset: the first byte the caller writes
            /// Makes the slice idle when the last copy of it is dropped. Hand a copy to each batch that reads it.
            std::shared_ptr<const void> Lease;
        };
        struct Full
        {
            uint64_t Asked     = 0;
            uint64_t InFlight  = 0;
            uint64_t Capacity  = 0;
            bool     NeverFits = false; // larger than the ceiling, or the slice could not be made
        };
        using Reservation = std::variant<Slice, Full>;

        /// The process's slices. Destroyed by VulkanContext::Shutdown (Destroy).
        static VulkanUploadRing& Get() noexcept;

        /// A slice of @p size bytes, or why not. Any thread; never waits for the GPU.
        Reservation Reserve( uint64_t size ) noexcept;

        /// One frame of the frame loop (VulkanRdgBackend::BeginFrame): every slice decides by kRule whether it
        /// stood idle long enough to be released.
        void CountFrame() noexcept;

        /// Frees every slice. The device is idle by then (CommandBufferAllocator::Destroy waited every upload);
        /// a lease dropped later retires into nothing.
        void Destroy() noexcept;

    private:
        struct SliceBuffer
        {
            VkBuffer             Buffer     = VK_NULL_HANDLE;
            VmaAllocation        Allocation = nullptr;
            std::byte*           Mapped     = nullptr;
            uint64_t             Size       = 0;
            uint64_t             LeaseId    = 0; // 0: idle
            ContentCapacityState Capacity;       // content = Size while leased, 0 while idle
        };
        struct Stats
        {
            uint64_t BytesInFlight     = 0;
            uint64_t PeakBytesInFlight = 0;
            uint64_t Reservations      = 0;
            uint64_t FullCount         = 0;
        };

        /// A mapped host slice of @p bytes into @p out, or false (logged with the VkResult).
        bool MakeLocked( uint64_t bytes, SliceBuffer& out ) noexcept;
        void ReleaseLocked( std::size_t index, bool idle ) noexcept;
        void Retire( uint64_t leaseId ) noexcept;
        void LogLocked() noexcept;

        mutable std::mutex       m_Mutex;
        std::vector<SliceBuffer> m_Slices;
        uint64_t                 m_Held      = 0; // the bytes of every live slice, leased or idle
        uint64_t                 m_NextLease = 0;
        bool                     m_Destroyed = false; // after the device's teardown no slice is made again
        Stats                    m_Stats;
        Stats                    m_Logged;
        std::chrono::steady_clock::time_point m_LastLog{};
    };
} // namespace Desert::Graphic::API::Vulkan
