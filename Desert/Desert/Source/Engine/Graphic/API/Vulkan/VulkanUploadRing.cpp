#include <Common/Core/Align.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUploadRing.hpp>

#include <algorithm>

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        using Common::AlignUp;

        constexpr double ToMiB( const uint64_t bytes ) noexcept
        {
            return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 );
        }
    } // namespace

    VulkanUploadRing& VulkanUploadRing::Get() noexcept
    {
        // A function static, not a Common::Singleton: the leases of the last textures may be dropped after
        // VulkanContext::Shutdown (Destroy); this object outlives them all, and a lease of a destroyed slice
        // retires into nothing.
        static VulkanUploadRing s_Ring;
        return s_Ring;
    }

    bool VulkanUploadRing::MakeLocked( const uint64_t bytes, SliceBuffer& out ) noexcept
    {
        VmaAllocator vma = VulkanAllocator::GetVMAAllocator();
        if ( vma == VK_NULL_HANDLE )
        {
            LOG_ERROR( "[Upload] ring: a {:.1f} MB slice was asked before the allocator exists", ToMiB( bytes ) );
            return false;
        }
        const VkBufferCreateInfo info{ .sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size        = bytes,
                                       .usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                       .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
        VmaAllocationCreateInfo  alloc{};
        // SYSTEM MEMORY, WRITTEN ONCE IN ORDER BY THE CPU, READ ONCE BY THE COPY ENGINE: AUTO_PREFER_HOST keeps it
        // out of the 256 MB BAR heap (DEVICE_LOCAL | HOST_VISIBLE) that SEQUENTIAL_WRITE alone could pick on a
        // resizable-BAR device, where staging would crowd the per-frame uniform rings. DEDICATED: a released slice
        // gives its memory back to the system, where a slice in a shared VMA block would leave the block standing.
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT |
                      VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        alloc.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VmaAllocationInfo made{};
        SliceBuffer       slice;
        const VkResult    result = vmaCreateBuffer( vma, &info, &alloc, &slice.Buffer, &slice.Allocation, &made );
        if ( result != VK_SUCCESS || made.pMappedData == nullptr )
        {
            LOG_ERROR( "[Upload] ring: a {:.1f} MB host staging slice was not made (VkResult {}, {}); the texture "
                       "is staged by levels",
                       ToMiB( bytes ), static_cast<int>( result ),
                       result == VK_SUCCESS ? "not mapped" : "allocation refused" );
            if ( result == VK_SUCCESS )
                vmaDestroyBuffer( vma, slice.Buffer, slice.Allocation );
            return false;
        }
        vmaSetAllocationName( vma, slice.Allocation, "UploadRing" );
        slice.Mapped   = static_cast<std::byte*>( made.pMappedData );
        slice.Size     = bytes;
        slice.Capacity = ContentCapacityState{ .Capacity = bytes, .FramesUnder = 0 };
        m_Held += bytes;
        VkMemoryPropertyFlags flags = 0;
        vmaGetMemoryTypeProperties( vma, made.memoryType, &flags );
        LOG_INFO( "[Upload] ring: slice of {:.1f} MB made, {} slices hold {:.1f} of {} MB, memory type {} ({})",
                  ToMiB( bytes ), m_Slices.size() + 1, ToMiB( m_Held ), kCapacity / ( 1024ull * 1024ull ),
                  made.memoryType,
                  ( flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) != 0 ? "DEVICE_LOCAL: BAR" : "system memory" );
        out = slice;
        return true;
    }

    void VulkanUploadRing::ReleaseLocked( const std::size_t index, const bool idle ) noexcept
    {
        const SliceBuffer slice = m_Slices[index];
        m_Slices.erase( m_Slices.begin() + static_cast<std::ptrdiff_t>( index ) );
        m_Held -= slice.Size;
        // Destroyed at once: an idle slice is read by no copy (its last lease was dropped after its batch's
        // submission completed).
        if ( VmaAllocator vma = VulkanAllocator::GetVMAAllocator(); vma != VK_NULL_HANDLE )
            vmaDestroyBuffer( vma, slice.Buffer, slice.Allocation );
        if ( idle )
        {
            LOG_INFO( "[Upload] ring: slice of {:.1f} MB released after {} idle frames, {} slices hold {:.1f} MB",
                      ToMiB( slice.Size ), kRule.ShrinkFrames, m_Slices.size(), ToMiB( m_Held ) );
        }
        else
        {
            LOG_INFO( "[Upload] ring: slice of {:.1f} MB released for a larger reservation under the ceiling, {} "
                      "slices hold {:.1f} MB",
                      ToMiB( slice.Size ), m_Slices.size(), ToMiB( m_Held ) );
        }
    }

    VulkanUploadRing::Reservation VulkanUploadRing::Reserve( const uint64_t size ) noexcept
    {
        const uint64_t         asked = AlignUp( std::max<uint64_t>( size, 1 ), kAlignment );
        const std::scoped_lock lock( m_Mutex );
        if ( m_Destroyed || asked > kCapacity )
        {
            ++m_Stats.FullCount;
            LogLocked();
            return Full{ size, m_Stats.BytesInFlight, kCapacity, true };
        }

        // The smallest idle slice that holds the bytes.
        std::size_t pick = m_Slices.size();
        for ( std::size_t index = 0; index < m_Slices.size(); ++index )
        {
            const SliceBuffer& slice = m_Slices[index];
            if ( slice.LeaseId == 0 && slice.Size >= asked &&
                 ( pick == m_Slices.size() || slice.Size < m_Slices[pick].Size ) )
                pick = index;
        }
        if ( pick == m_Slices.size() )
        {
            // None: a slice of the request's own size. The idle slices are all too small for it; they give their
            // bytes back when that makes room under the ceiling, and stay when the leased slices alone leave none.
            const uint64_t bytes = GrownCapacity( asked, kRule );
            if ( m_Stats.BytesInFlight + bytes > kCapacity )
            {
                ++m_Stats.FullCount;
                LogLocked();
                return Full{ size, m_Stats.BytesInFlight, kCapacity, false };
            }
            for ( std::size_t index = m_Slices.size(); index-- > 0 && m_Held + bytes > kCapacity; )
                if ( m_Slices[index].LeaseId == 0 )
                    ReleaseLocked( index, false );
            SliceBuffer made;
            if ( !MakeLocked( bytes, made ) )
            {
                ++m_Stats.FullCount;
                LogLocked();
                return Full{ size, m_Stats.BytesInFlight, kCapacity, true };
            }
            m_Slices.push_back( made );
            pick = m_Slices.size() - 1;
        }

        SliceBuffer&   leased       = m_Slices[pick];
        const uint64_t id           = ++m_NextLease;
        leased.LeaseId              = id;
        leased.Capacity.FramesUnder = 0; // a lease starts the idle count again, even one retired before CountFrame
        m_Stats.BytesInFlight += leased.Size;
        m_Stats.PeakBytesInFlight = std::max( m_Stats.PeakBytesInFlight, m_Stats.BytesInFlight );
        ++m_Stats.Reservations;
        LogLocked();

        Slice slice;
        slice.Buffer = leased.Buffer;
        slice.Offset = 0;
        slice.Size   = size;
        slice.Mapped = leased.Mapped;
        // THE LEASE POINTS AT THE RING, NEVER AT NULL: a shared_ptr made from nullptr with a deleter owns a
        // control block yet tests false, and `if ( lease )` in RecordUploadStep read every staged texture as
        // unstaged and copied from its released pixels (null + offset: the AV of land-cpu4's first ring run).
        slice.Lease = std::shared_ptr<const void>( static_cast<const void*>( this ),
                                                   [this, id]( const void* ) { Retire( id ); } );
        return slice;
    }

    void VulkanUploadRing::Retire( const uint64_t leaseId ) noexcept
    {
        const std::scoped_lock lock( m_Mutex );
        const auto             it = std::find_if( m_Slices.begin(), m_Slices.end(),
                                                  [leaseId]( const SliceBuffer& slice ) { return slice.LeaseId == leaseId; } );
        if ( it == m_Slices.end() )
            return; // Destroy ran first: the slice went with the device
        it->LeaseId = 0;
        m_Stats.BytesInFlight -= it->Size;
        LogLocked();
    }

    void VulkanUploadRing::CountFrame() noexcept
    {
        const std::scoped_lock lock( m_Mutex );
        for ( std::size_t index = m_Slices.size(); index-- > 0; )
        {
            SliceBuffer&   slice   = m_Slices[index];
            const uint64_t content = slice.LeaseId != 0 ? slice.Size : 0;
            // A leased slice keeps its size (content == capacity: Keep); an idle one counts frames under half
            // until the rule releases it. Grow and Shrink cannot come: the content is the slice or nothing.
            if ( DecideCapacity( content, slice.Capacity, kRule ).Verdict == CapacityVerdict::Release )
                ReleaseLocked( index, true );
        }
    }

    void VulkanUploadRing::LogLocked() noexcept
    {
        // THE '[Upload] ring' LINE: what the slices hold for the GPU and how often a reservation did not fit. At
        // most every two seconds and only when a count moved, so a streaming walk logs its curve, an idle frame
        // nothing.
        const auto now = std::chrono::steady_clock::now();
        if ( now - m_LastLog < std::chrono::seconds( 2 ) )
            return;
        if ( m_Stats.Reservations == m_Logged.Reservations && m_Stats.FullCount == m_Logged.FullCount &&
             m_Stats.BytesInFlight == m_Logged.BytesInFlight )
            return;
        m_LastLog = now;
        m_Logged  = m_Stats;
        LOG_INFO( "[Upload] ring: {:.1f} MB in flight, {:.1f} MB held of {} MB (peak {:.1f} MB), {} slices live, "
                  "{} reservations, {} full",
                  ToMiB( m_Stats.BytesInFlight ), ToMiB( m_Held ), kCapacity / ( 1024ull * 1024ull ),
                  ToMiB( m_Stats.PeakBytesInFlight ), m_Slices.size(), m_Stats.Reservations, m_Stats.FullCount );
    }

    void VulkanUploadRing::Destroy() noexcept
    {
        const std::scoped_lock lock( m_Mutex );
        if ( VmaAllocator vma = VulkanAllocator::GetVMAAllocator(); vma != VK_NULL_HANDLE )
            for ( const SliceBuffer& slice : m_Slices )
                vmaDestroyBuffer( vma, slice.Buffer, slice.Allocation );
        m_Slices.clear();
        m_Held                = 0;
        m_Destroyed           = true; // no slice is made again after the device's teardown
        m_Stats.BytesInFlight = 0;
    }
} // namespace Desert::Graphic::API::Vulkan
