#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/DeviceCapsProbe.hpp>
#include <vk-bootstrap/VkBootstrap.h>

#include <array>
#include <Engine/Graphic/GpuMemoryBudget.hpp>

#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Memory/HostMemoryTag.hpp>
#include <Common/Utilities/ProcessMemory.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Graphic/DeviceLost.hpp>
#include <Engine/Graphic/API/UnreadRelease.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanRenderGraph.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>
#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <format>
#include <string>
#include <vector>

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        static VmaAllocator s_VmaAllocator = VK_NULL_HANDLE;

        // THE DETAILED MAP, ONE ALLOCATION AT A TIME. Every allocation the engine makes is named at creation (the
        // ledger tag, "RDG <resource>", "RDG heap <graph>"), so VMA's own detailed map (vmaBuildStatsString,
        // detailedMap) is the account nothing can slip past. One walker, read only through CollectByName below.
        // Milliseconds over a large scene: never per frame.
        std::string_view JsonStringAfter( const std::string_view object, const std::string_view key )
        {
            const std::size_t at = object.find( key );
            if ( at == std::string_view::npos )
                return {};
            const std::size_t open  = object.find( '"', at + key.size() );
            const std::size_t close = open == std::string_view::npos ? open : object.find( '"', open + 1 );
            return close == std::string_view::npos ? std::string_view{} : object.substr( open + 1, close - open - 1 );
        }

        uint64_t JsonNumberAfter( const std::string_view object, const std::string_view key )
        {
            const std::size_t at = object.find( key );
            if ( at == std::string_view::npos )
                return 0;
            std::size_t digit = object.find_first_of( "0123456789", at + key.size() );
            uint64_t    value = 0;
            for ( ; digit < object.size() && object[digit] >= '0' && object[digit] <= '9'; ++digit )
                value = value * 10 + static_cast<uint64_t>( object[digit] - '0' );
            return value;
        }

        // @p visit( type, size, name, object ) for every live allocation; false when VMA returned no map (and then
        // nothing was visited).
        template <typename Visit>
        bool WalkDetailedMap( VmaAllocator allocator, Visit&& visit )
        {
            char* json = nullptr;
            vmaBuildStatsString( allocator, &json, VK_TRUE );
            if ( json == nullptr )
                return false;
            const std::string_view map( json );
            // Each allocation is one flat JSON object: {"Offset"?, "Type", "Size", "Usage", "Name"?}.
            for ( std::size_t at = map.find( "\"Type\"" ); at != std::string_view::npos;
                  at             = map.find( "\"Type\"", at + 1 ) )
            {
                const std::size_t      begin  = map.rfind( '{', at );
                const std::size_t      end    = map.find( '}', at );
                const std::string_view object = map.substr( begin, end - begin );
                if ( object.find( '{', 1 ) != std::string_view::npos )
                    continue; // a block or pool object, not an allocation
                const std::string_view type = JsonStringAfter( object, "\"Type\"" );
                if ( type == "FREE" )
                    continue;
                visit( type, JsonNumberAfter( object, "\"Size\"" ), JsonStringAfter( object, "\"Name\"" ), object );
            }
            vmaFreeStatsString( allocator, json );
            return true;
        }

        // THE DETAILED MAP, SUMMED BY NAME (BISTRO-MEM-2 p4, MEM-BUDGET5 D8): the one walk-by-name its three
        // readers share - the memory window's split by owner (ReadAllocatorOwners, once per `frames` step), the
        // palette's log of every name (VulkanAllocator::AllocationsByName) and the dev census (DetailedMapByName)
        // - so the log and the window cannot disagree about which name is whose. An allocation without a name is
        // one no creation path recorded, grouped by its suballocation type and Vulkan usage flags so the group
        // says what it is. A named row's class is left Direct: only the allocator, which holds the ledgers,
        // refines it. The rows partition VMA's allocation total; largest first, ties by name. Empty when VMA
        // returned no map.
        std::optional<std::vector<NamedAllocations>> CollectByName( VmaAllocator allocator )
        {
            std::unordered_map<std::string, NamedAllocations> byName;
            const bool                                        read = WalkDetailedMap(
                 allocator,
                 [&byName]( const std::string_view type, const uint64_t size, const std::string_view name,
                            const std::string_view object )
                 {
                     std::string key = name.empty() ? std::format( "(unnamed) {} usage {:#x}", type,
                                                                                                          JsonNumberAfter( object, "\"Usage\"" ) )
                                                                                           : std::string( name );
                     const auto [found, inserted] = byName.try_emplace( key );
                     NamedAllocations& row = found->second;
                     if ( inserted )
                     {
                         row.Name  = std::move( key );
                         row.Owner = MemoryOwnerOf( name );
                         row.Class = name.empty() ? AllocationNameClass::Unnamed : AllocationNameClass::Direct;
                     }
                     ++row.Count;
                     row.Bytes += size;
                 } );
            if ( !read )
                return std::nullopt;
            std::vector<NamedAllocations> rows;
            rows.reserve( byName.size() );
            for ( auto& [key, row] : byName )
                rows.push_back( std::move( row ) );
            std::ranges::sort( rows, []( const NamedAllocations& a, const NamedAllocations& b )
                               { return a.Bytes != b.Bytes ? a.Bytes > b.Bytes : a.Name < b.Name; } );
            return rows;
        }

#if DESERT_DEV_INSTRUMENTS
        // THE CENSUS'S VIEW OF THE MAP (read at a footprint peak only): its printed groups, its four class sums
        // and its owner rows: every live allocation falls in exactly one class and one owner, so each set sums to
        // VMA's allocation total. The classes here are by NAME PREFIX on purpose - the gap rows ask which ledger
        // SHOULD hold a name and subtract that ledger's own sum from it.
        struct DetailedMap
        {
            std::string Text;
            bool        Read         = false; // vmaBuildStatsString returned a map; the sums below are zero otherwise
            std::size_t LedgerTags   = 0;     // named, not "RDG ...": the allocator's tag ledger should hold them
            std::size_t RdgExtracted = 0;     // "RDG <resource>": RdgDedicatedLedger should hold them
            std::size_t RdgHeaps     = 0;     // "RDG heap <graph>": the ResourceLedger's transient heap rows
            std::size_t Unnamed      = 0;     // no creation path named them
            // By MemoryOwnerOf (MemoryWindow.hpp): the memory window's rows, at the census's moment.
            std::array<uint64_t, kMemoryOwnerCount>    OwnerBytes{};
            std::array<std::size_t, kMemoryOwnerCount> OwnerCount{};
        };

        DetailedMap DetailedMapByName( VmaAllocator allocator, std::size_t rows )
        {
            DetailedMap result;
            struct Group
            {
                std::size_t Bytes = 0;
                std::size_t Count = 0;
            };
            std::unordered_map<std::string, Group> named;
            std::unordered_map<std::string, Group> unnamed;
            const std::optional<std::vector<NamedAllocations>> byName = CollectByName( allocator );
            result.Read                                               = byName.has_value();
            if ( !result.Read )
            {
                result.Text = " (vmaBuildStatsString returned nothing)";
                return result;
            }
            for ( const NamedAllocations& row : *byName )
            {
                const std::string_view name    = row.Name;
                const bool             noName  = row.Class == AllocationNameClass::Unnamed;
                const bool             rdgHeap = !noName && name.starts_with( "RDG heap " );
                const bool             rdg     = !noName && !rdgHeap && name.starts_with( "RDG " );
                ( noName    ? result.Unnamed
                  : rdgHeap ? result.RdgHeaps
                  : rdg     ? result.RdgExtracted
                            : result.LedgerTags ) += static_cast<std::size_t>( row.Bytes );
                const auto owner = static_cast<std::size_t>( row.Owner );
                result.OwnerBytes[owner] += row.Bytes;
                result.OwnerCount[owner] += row.Count;
                Group& group = noName ? unnamed[row.Name]
                                      : named[rdgHeap ? row.Name
                                              : rdg   ? std::string( "RDG extracted (all)" )
                                                      : std::string( "ledger tags (all)" )];
                group.Bytes += static_cast<std::size_t>( row.Bytes );
                group.Count += row.Count;
            }
            const auto print = [&]( std::string_view title, const std::unordered_map<std::string, Group>& groups )
            {
                std::vector<std::pair<std::string, Group>> sorted( groups.begin(), groups.end() );
                std::ranges::sort( sorted, []( const auto& a, const auto& b )
                                   { return a.second.Bytes > b.second.Bytes; } );
                std::size_t total = 0;
                for ( const auto& [key, group] : sorted )
                    total += group.Bytes;
                std::string out = std::format( "\n  VMA detailed map, {}: {:.1f} MB", title,
                                               static_cast<double>( total ) / ( 1024.0 * 1024.0 ) );
                for ( std::size_t i = 0; i < sorted.size() && i < rows; ++i )
                    out += std::format( "\n    {:<56} x{:<6} {:9.1f} MB", sorted[i].first, sorted[i].second.Count,
                                        static_cast<double>( sorted[i].second.Bytes ) / ( 1024.0 * 1024.0 ) );
                return out;
            };
            result.Text = print( "named (ledger / RDG extracted / RDG heaps by graph)", named ) +
                          print( "UNNAMED (no creation path recorded it)", unnamed );
            return result;
        }
#endif

        // The ledger keys a row by the allocation's address: VmaAllocation is an opaque pointer and its
        // value is the identity, never dereferenced through the integer.
        // RELEASE THE ROW BEFORE vmaDestroy*, everywhere. A staging copy is destroyed by whichever thread runs
        // CommandBufferAllocator::CollectFinished (the render thread or a loader thread), while other loader
        // threads allocate. VMA may hand the freed VmaAllocation to the next vmaCreate* at once; destroyed first,
        // a concurrent Record of the reused key could land before this Release and be erased by it, leaving a
        // live allocation out of the census. The ledger itself is locked (AllocationLedger::m_Mutex).
        uint64_t LedgerKey( VmaAllocation allocation )
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            return reinterpret_cast<uint64_t>( allocation );
        }
    }

    void VulkanAllocator::Init( const std::shared_ptr<VulkanLogicalDevice>& device, VkInstance instance )
    {
        if ( s_VmaAllocator != VK_NULL_HANDLE )
        {
            vmaDestroyAllocator( s_VmaAllocator );
            s_VmaAllocator = VK_NULL_HANDLE;
        }

        VmaAllocatorCreateInfo allocatorInfo = {};
        // VMA's contract: never above the DEVICE's version (it calls core entry points of the version it is
        // told). min(device, 1.3) is DeviceCaps' used version — the same one routing planned against.
        allocatorInfo.vulkanApiVersion       = device->GetPhysicalDevice()->GetDeviceCaps().UsedApiVersion;
        allocatorInfo.physicalDevice         = device->GetPhysicalDevice()->GetVulkanPhysicalDevice();
        allocatorInfo.device                 = device->GetVulkanLogicalDevice();
        allocatorInfo.instance               = instance;
        m_DeviceCaps                         = device->GetPhysicalDevice()->GetDeviceCaps();
        m_Sharing                            = device->GetPhysicalDevice()->GetResourceSharing();
        // A buffer created with SHADER_DEVICE_ADDRESS (a BLAS build input, an acceleration structure, its
        // scratch) must be bound to memory allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT; VMA adds it
        // only when told. Only where the device enabled bufferDeviceAddress — the flag is invalid otherwise.
        if ( m_DeviceCaps.Has( Capability::BufferDeviceAddress ) )
            allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
        // --device-profile (DeviceCaps::Profile, VideoMemoryMiB): every device-local heap capped at the profiled
        // card's memory, so VMA refuses an allocation past it (VK_ERROR_OUT_OF_DEVICE_MEMORY) and reports the
        // capped size. With VK_EXT_memory_budget enabled VMA reads the driver's budget and clamps it to the same
        // cap (vmaGetHeapBudgets: the census). Without a profile neither is set: the allocator is as before.
        std::array<VkDeviceSize, VK_MAX_MEMORY_HEAPS> heapLimits{};
        if ( m_DeviceCaps.Profile.VideoMemoryMiB != 0 )
        {
            const VkPhysicalDeviceMemoryProperties& memory =
                 device->GetPhysicalDevice()->GetBootstrapDevice().memory_properties;
            heapLimits.fill( VK_WHOLE_SIZE );
            for ( uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap )
                if ( ( memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) != 0 )
                    heapLimits[heap] =
                         ProfiledDeviceLocalBytes( m_DeviceCaps.Profile, memory.memoryHeaps[heap].size );
            allocatorInfo.pHeapSizeLimit = heapLimits.data();
            if ( m_DeviceCaps.Has( Capability::MemoryBudget ) )
                allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        }

        VK_CHECK_RESULT( vmaCreateAllocator( &allocatorInfo, &s_VmaAllocator ) );

        // HELD, NOT LOOKED UP. Every destroy below used to reach the VkDevice through
        // EngineContext::GetDevice(), which is a weak_ptr::lock() — and the one moment this class most
        // needs a device is INSIDE ~VulkanLogicalDevice, where that lock() answers null because the
        // shared_ptr is already expiring. The teardown drain therefore destroyed nothing and said nothing,
        // which is the silent-empty-success shape the contract forbids. The allocator was created for
        // exactly one device; holding its handle is the single source of truth for which one.
        m_Device = device->GetVulkanLogicalDevice();
    }

    void VulkanAllocator::Shutdown()
    {
        // The sampling job reads the VMA allocator and the ledger: it ends before either goes.
        WaitMemorySampling();
        if ( s_VmaAllocator != VK_NULL_HANDLE )
        {
            // The device is idle here (VulkanContext::Shutdown drained the queues first): the zero buffer no
            // longer has a reader.
            if ( m_ZeroBufferAllocation != VK_NULL_HANDLE )
            {
                m_Ledger.Release( LedgerKey( m_ZeroBufferAllocation ) );
                vmaDestroyBuffer( s_VmaAllocator, m_ZeroBuffer, m_ZeroBufferAllocation );
                m_ZeroBuffer           = VK_NULL_HANDLE;
                m_ZeroBufferAllocation = VK_NULL_HANDLE;
            }
            vmaDestroyAllocator( s_VmaAllocator );
            s_VmaAllocator = VK_NULL_HANDLE;
        }
    }

    Common::ResultStr<VkBuffer> VulkanAllocator::RT_ZeroBuffer()
    {
        const std::scoped_lock lock( m_ZeroBufferMutex );
        if ( m_ZeroBuffer != VK_NULL_HANDLE )
            return Common::MakeSuccess( m_ZeroBuffer );
        constexpr VkDeviceSize   kBytes = 65536;
        const VkBufferCreateInfo info{ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size  = kBytes,
                                       .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        VkBuffer                 buffer = VK_NULL_HANDLE;
        const auto allocated = RT_AllocateBuffer( "ZeroBuffer", info, VMA_MEMORY_USAGE_CPU_TO_GPU, buffer );
        if ( !allocated.IsSuccess() )
            return Common::MakeError<VkBuffer>( allocated.GetError() );
        const VmaAllocation allocation = allocated.GetValue();
        {
            // Fill flushes what it wrote on a non-coherent heap, while the allocation is still mapped (a
            // flush after the unmap is outside the mapping vkFlushMappedMemoryRanges requires).
            MappedMemory mapped = MapMemory( allocation );
            if ( const auto filled = mapped.Fill( 0, kBytes ); !filled.IsSuccess() )
            {
                m_Ledger.Release( LedgerKey( allocation ) );
                vmaDestroyBuffer( s_VmaAllocator, buffer, allocation );
                return Common::MakeFormattedError<VkBuffer>( "zeroing the zero buffer failed: {}",
                                                             filled.GetError() );
            }
        }
        m_ZeroBuffer           = buffer;
        m_ZeroBufferAllocation = allocation;
        return Common::MakeSuccess( m_ZeroBuffer );
    }

    VmaAllocator& VulkanAllocator::GetVMAAllocator()
    {
        return s_VmaAllocator;
    }

    VulkanAllocator& VulkanAllocator::Current()
    {
        return *SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator();
    }

    Common::ResultStr<VmaAllocation> VulkanAllocator::RT_AllocateBuffer( const std::string& tag, const VkBufferCreateInfo& bufferCreateInfo,
                                                                          VmaMemoryUsage usage, VkBuffer& outBuffer )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE ) return Common::MakeError<VmaAllocation>( "VmaAllocator is null" );

        VmaAllocationCreateInfo allocInfo = {};
        allocInfo.usage                   = usage;

        VkBufferCreateInfo localInfo = bufferCreateInfo;
        if ( localInfo.size == 0 ) localInfo.size = 1; // Vulkan requires size > 0
        // THE ONE PLACE a buffer's queue-family sharing is decided, whatever the caller's create info said
        // (VulkanResourceSharing.hpp: CONCURRENT across the device's families, so a read on async compute that no
        // graph declared - an upload, a device address - is never a read on a family that does not own it).
        m_Sharing.ApplyTo( localInfo );

        // Initialised, because a caller that ignores the result below must get a NULL handle rather
        // than a stack value: null is refused by the validation layers at the point of use and names
        // the buffer, whereas garbage is undefined behaviour with no diagnostic anywhere.
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkResult res = vmaCreateBuffer( s_VmaAllocator, &localInfo, &allocInfo, &outBuffer, &allocation, nullptr );
        if ( res != VK_SUCCESS )
        {
            // ANSWER THE FAILURE THROUGH THE RESULT — the channel is already in the signature. This
            // used to LOG_ERROR, DESERT_VERIFY( false ) and then `return MakeSuccess( allocation )`,
            // which is worse than either half on its own: the verify aborted the process in EVERY
            // configuration (it has no NDEBUG guard), so a player hit by VK_ERROR_OUT_OF_DEVICE_MEMORY
            // - an external, recoverable condition - crashed outright; and on the paths that somehow
            // got past it the function reported SUCCESS carrying an uninitialised handle, which made
            // every `if ( !result )` above it dead code. ReadFileContent lost its own DESERT_VERIFY
            // for exactly this reason: a primitive cannot know whether its caller can survive the
            // failure, so it names the failure and lets the caller decide.
            LOG_ERROR( "[VmaAllocator] vmaCreateBuffer failed for tag '{}' (requested size: {}) with VkResult: {} ({})", tag, bufferCreateInfo.size, (int)res, VkResultToString(res) );
            return Common::MakeFormattedError<VmaAllocation>(
                 "vmaCreateBuffer failed for tag '{}' (requested size: {}) with VkResult {} ({})", tag,
                 bufferCreateInfo.size, (int)res, VkResultToString( res ) );
        }

        if ( PoisonNewMemory() )
        {
            // Only memory the CPU can reach: a GPU-only buffer is written by a staging copy before any
            // shader sees it, and poisoning it would need a command buffer this primitive does not own.
            VkMemoryPropertyFlags props = 0;
            vmaGetAllocationMemoryProperties( s_VmaAllocator, allocation, &props );
            if ( ( props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ) != 0 )
            {
                // Fill flushes the poisoned range itself on a non-coherent heap.
                MappedMemory mapped = MapMemory( allocation );
                if ( auto filled = mapped.Fill( 0xCD, mapped.GetSize() ); !filled.IsSuccess() )
                {
                    LOG_WARN( "[VmaAllocator] poisoning '{}' was refused: {}", tag, filled.GetError() );
                }
            }
        }

        // VMA keeps the tag on the allocation too: the census's detailed map (vmaBuildStatsString) then names
        // every allocation a ledger row covers, and an unnamed one is memory no ledger accounts for.
        vmaSetAllocationName( s_VmaAllocator, allocation, tag.c_str() );
        m_Ledger.Record( LedgerKey( allocation ), tag, AllocationSize( allocation ) );
        return Common::MakeSuccess( allocation );
    }

    bool VulkanAllocator::PoisonNewMemory()
    {
#if defined( DESERT_CONFIG_DEBUG )
        static const bool s_Poison = []
        {
            // Read once, from a function-local static, before any render thread exists; nothing sets the
            // environment afterwards.
            // NOLINTNEXTLINE(concurrency-mt-unsafe)
            const char* value  = std::getenv( "DESERT_POISON_NEW_MEMORY" );
            const bool  poison = value != nullptr && value[0] != '\0' && value[0] != '0';
            if ( poison )
                LOG_WARN( "[VmaAllocator] DESERT_POISON_NEW_MEMORY is set: new host-visible buffers are filled "
                          "with 0xCD and new 2D images without data are cleared to NaN / 0xCD" );
            return poison;
        }();
        return s_Poison;
#else
        return false;
#endif
    }

    Common::ResultStr<VmaAllocation> VulkanAllocator::RT_AllocateImage( const std::string& tag, const VkImageCreateInfo& imageCreateInfo,
                                                                         VmaMemoryUsage usage, VkImage& outImage )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE ) return Common::MakeError<VmaAllocation>( "VmaAllocator is null" );

        VmaAllocationCreateInfo allocInfo = {};
        allocInfo.usage                   = usage;

        // The image's queue-family sharing is decided here and only here, as for RT_AllocateBuffer: an uploaded
        // texture a bindless read on async compute reaches is CONCURRENT (VulkanResourceSharing.hpp).
        VkImageCreateInfo localInfo = imageCreateInfo;
        m_Sharing.ApplyTo( localInfo );

        VmaAllocation allocation = VK_NULL_HANDLE; // see RT_AllocateBuffer above
        VkResult res = vmaCreateImage( s_VmaAllocator, &localInfo, &allocInfo, &outImage, &allocation, nullptr );
        if ( res != VK_SUCCESS )
        {
            // Same reasoning as RT_AllocateBuffer above, and the same defect it fixes.
            LOG_ERROR( "[VmaAllocator] vmaCreateImage failed for tag '{}' with VkResult: {} ({})", tag, (int)res, VkResultToString(res) );
            return Common::MakeFormattedError<VmaAllocation>(
                 "vmaCreateImage failed for tag '{}' with VkResult {} ({})", tag, (int)res,
                 VkResultToString( res ) );
        }

        // VMA keeps the tag on the allocation too: the census's detailed map (vmaBuildStatsString) then names
        // every allocation a ledger row covers, and an unnamed one is memory no ledger accounts for.
        vmaSetAllocationName( s_VmaAllocator, allocation, tag.c_str() );
        m_Ledger.Record( LedgerKey( allocation ), tag, AllocationSize( allocation ) );
        return Common::MakeSuccess( allocation );
    }

    std::size_t VulkanAllocator::AllocationSize( VmaAllocation allocation )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE || allocation == VK_NULL_HANDLE )
            return 0;
        VmaAllocationInfo info{};
        vmaGetAllocationInfo( s_VmaAllocator, allocation, &info );
        return static_cast<std::size_t>( info.size );
    }

    void VulkanAllocator::RT_DestroyBuffer( VkBuffer buffer, VmaAllocation allocation )
    {
        if ( !buffer || !allocation )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_BufferDeletionQueue.push_back( { buffer, allocation, queuedFrame } );
        m_OwedBytes.fetch_add( AllocationSize( allocation ), std::memory_order_relaxed );
    }

    void VulkanAllocator::RT_ReleaseStaging( VkBuffer buffer, VmaAllocation allocation,
                                             const Common::ResultStr<VkResult>& flushed )
    {
        if ( buffer == VK_NULL_HANDLE || allocation == VK_NULL_HANDLE )
            return;
        if ( !flushed.IsSuccess() || flushed.GetValue() != VK_SUCCESS || s_VmaAllocator == VK_NULL_HANDLE )
        {
            RT_DestroyBuffer( buffer, allocation );
            return;
        }
        // The one buffer this allocator destroys outside its queue: the blocking upload that read it was waited
        // (flushed). Named, so a use-after-free hunt can rule it in or out (GPUSCENE-UAF-2).
        LOG_DEBUG(
             "[VulkanAllocator] staging buffer '{}' ({} bytes) destroyed at once: its blocking upload was waited",
             m_Ledger.TagOf( LedgerKey( allocation ) ), AllocationSize( allocation ) );
        m_Ledger.Release( LedgerKey( allocation ) );
        vmaDestroyBuffer( s_VmaAllocator, buffer, allocation );
    }

    void VulkanAllocator::LogCensusIfDue()
    {
        const auto             now = std::chrono::steady_clock::now();
        const std::scoped_lock sampling( m_SamplingMutex );
        if ( s_VmaAllocator == VK_NULL_HANDLE || now - m_LastCensus < std::chrono::seconds( 1 ) )
            return;
        m_LastCensus = now;
        // THE LEVEL GATE FIRST (Common::Logger::SetLevel): the per-second line below is a debug line, and
        // building it - a sorted ledger copy, a map of every tag, formatted heap and tag rows - for a line the
        // gate then drops was the whole census cost in a Release run. Only the dev peak census is unconditional.
        const bool debug = Common::Logger::Level() <= spdlog::level::debug;
#if DESERT_DEV_INSTRUMENTS
        constexpr uint64_t kCensusPeakStep = 128ull * 1024ull * 1024ull;
        // The process's own footprint, read here (one syscall a second): MemoryWatch samples only inside its
        // watch windows after a scene load, and the Bistro peak comes minutes later, at the hand-over. The
        // PHYSICAL footprint, not the resident set: on unified memory the resident set leaves out every Metal
        // allocation (1.7 GB resident at a 6.4 GB kill), and phys_footprint is the number the process is killed
        // on.
        const uint64_t peak    = Common::Utils::ReadProcessFootprint().Physical;
        const bool     peakDue = peak >= m_CensusPeakReported + kCensusPeakStep;
        if ( !debug && !peakDue )
            return;
#else
        if ( !debug )
            return;
#endif
        constexpr double                        MB = 1024.0 * 1024.0;
        std::string                             heaps;
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties( s_VmaAllocator, &props );
        std::vector<VmaBudget> budgets( props != nullptr ? props->memoryHeapCount : 0 );
        if ( !budgets.empty() )
            vmaGetHeapBudgets( s_VmaAllocator, budgets.data() );
        const auto  byTag = m_Ledger.ByTag();
        std::string tags;
        std::string grew;
        if ( debug )
        {
            for ( std::size_t heap = 0; heap < budgets.size(); ++heap )
                heaps += std::format( " heap{}: blocks {:.1f} MB, allocations {:.1f} MB, driver usage {:.1f} MB;",
                                      heap, static_cast<double>( budgets[heap].statistics.blockBytes ) / MB,
                                      static_cast<double>( budgets[heap].statistics.allocationBytes ) / MB,
                                      static_cast<double>( budgets[heap].usage ) / MB );
            for ( std::size_t i = 0; i < byTag.size() && i < 6; ++i )
                tags += std::format( " {} x{} {:.1f} MB;", byTag[i].Tag, byTag[i].Count,
                                     static_cast<double>( byTag[i].Bytes ) / MB );
            std::vector<std::pair<std::ptrdiff_t, const AllocationLedger::TagTotal*>> growth;
            std::unordered_map<std::string, std::size_t>                              bytesNow;
            for ( const auto& total : byTag )
            {
                bytesNow[total.Tag] = total.Bytes;
                const auto last     = m_LastCensusBytes.find( total.Tag );
                const auto before   = last != m_LastCensusBytes.end() ? last->second : std::size_t{ 0 };
                if ( total.Bytes > before )
                    growth.emplace_back( static_cast<std::ptrdiff_t>( total.Bytes - before ), &total );
            }
            std::ranges::sort( growth, []( const auto& a, const auto& b ) { return a.first > b.first; } );
            for ( std::size_t i = 0; i < growth.size() && i < 6; ++i )
                grew += std::format( " {} +{:.1f} MB (x{} {:.1f} MB);", growth[i].second->Tag,
                                     static_cast<double>( growth[i].first ) / MB, growth[i].second->Count,
                                     static_cast<double>( growth[i].second->Bytes ) / MB );
            m_LastCensusBytes = std::move( bytesNow );
        }

#if DESERT_DEV_INSTRUMENTS
        // THE CENSUS BY SUBSYSTEM, at every new resident peak (BISTRO-MEM-2). The line above names the six largest
        // tags; a view killed for its memory (Bistro Lit, 6386 MB) needs the whole account at the peak: the
        // allocator's rows by owner (the memory window's split), the allocations no ledger row covers (the render
        // graph's transient heaps and resources, VulkanRdgTransient / VulkanRenderGraph), the owners
        // (ResourceLedger) and the process/device readout - all at one moment, so they subtract.
        // The peak and its threshold were read above, before the level gate.
        if ( peakDue )
        {
            m_CensusPeakReported = peak;
            // THE ROWS BY OWNER (MEM-BUDGET2 D3): the memory window's split - MemoryOwnerOf over VMA's detailed map
            // (MemoryWindow.hpp) - at the census's peak, so a census and a profile dump name the same owners and a
            // package's row reads the same in both. Owed deletion is inside the rows: its allocations are live.
            const DetailedMap map = DetailedMapByName( s_VmaAllocator, 16 );
            std::string       bySubsystem;
            if ( map.Read )
            {
                for ( std::size_t owner = 0; owner < kMemoryOwnerCount; ++owner )
                    bySubsystem += std::format( "\n  {:<40} x{:<6} {:9.1f} MB", kMemoryOwnerKeys[owner],
                                                map.OwnerCount[owner],
                                                static_cast<double>( map.OwnerBytes[owner] ) / MB );
            }
            {
                std::size_t owedCount = 0;
                {
                    const std::lock_guard lock( m_DeletionMutex );
                    owedCount = m_BufferDeletionQueue.size() + m_ImageDeletionQueue.size();
                }
                bySubsystem += std::format( "\n  {:<40} x{:<6} {:9.1f} MB", "  of which owed deletion (in the rows above)",
                                            owedCount, static_cast<double>( OwedBytes() ) / MB );
            }
            std::size_t allocated = 0;
            std::size_t vmaBlocks = 0;
            for ( const VmaBudget& budget : budgets )
            {
                allocated += static_cast<std::size_t>( budget.statistics.allocationBytes );
                vmaBlocks += static_cast<std::size_t>( budget.statistics.blockBytes );
            }
            // UNUSED BLOCK BYTES BY HEAP AND MEMORY TYPE (MEM-BUDGET2 D6 experiment): what the allocator holds from
            // the driver and placed nothing in (blocks - allocations), beside the blocks, per memory type - the
            // number that says whether a block size or a pool's growth is the waste.
            {
                VmaTotalStatistics stats{};
                vmaCalculateStatistics( s_VmaAllocator, &stats );
                for ( uint32_t type = 0; props != nullptr && type < props->memoryTypeCount; ++type )
                {
                    const VmaStatistics& typeStats = stats.memoryType[type].statistics;
                    if ( typeStats.blockBytes == 0 )
                        continue;
                    bySubsystem += std::format(
                         "\n  VMA heap{} type{} (flags {:#x}): blocks {:.1f} MB x{}, allocations {:.1f} MB, unused {:.1f} MB",
                         props->memoryTypes[type].heapIndex, type, props->memoryTypes[type].propertyFlags,
                         static_cast<double>( typeStats.blockBytes ) / MB, typeStats.blockCount,
                         static_cast<double>( typeStats.allocationBytes ) / MB,
                         static_cast<double>( typeStats.blockBytes - typeStats.allocationBytes ) / MB );
                }
            }
            const std::size_t ledgered = m_Ledger.LiveBytes();
            // The render graph's transient heaps are VMA allocations outside the tag ledger: their own row, from
            // the ResourceLedger rows VulkanRdgTransientAllocator opens with each heap (retired heaps included).
            const ResourceCensus owners = ResourceLedger::Take();
            const auto transient = static_cast<std::size_t>( owners.BytesFor( ResourceOwner::Device, ResourceKind::TransientHeap ) );
            bySubsystem += std::format( "\n  {:<40} x{:<6} {:9.1f} MB", "render graph transient heaps (RDG)",
                                        owners.KnownFor( ResourceOwner::Device, ResourceKind::TransientHeap ),
                                        static_cast<double>( transient ) / MB );
            // The render graph's dedicated resources (extracted transients: histories, readbacks) - VMA
            // allocations outside the tag ledger too, in their own ledger by resource name (VulkanRdgPool).
            const AllocationLedger& dedicated      = RdgDedicatedLedger();
            const std::size_t       dedicatedBytes = dedicated.LiveBytes();
            bySubsystem += std::format( "\n  {:<40} x{:<6} {:9.1f} MB", "render graph extracted resources (RDG)",
                                        dedicated.LiveCount(), static_cast<double>( dedicatedBytes ) / MB );
            // THE GAP ROWS SUBTRACT THE MAP, NOT THE CATEGORIES (MEM-BUDGET D1). VMA's detailed map puts every live
            // allocation in one class by its name; each class minus the ledger that should hold it is the bytes
            // that ledger misses (signed: a ledger can also still hold what VMA already freed). The four map classes
            // sum to the map's total - VMA's allocation total - as the owner rows above do, and no row is a
            // difference between two counts of different objects.
            const auto signedMB = []( std::size_t from, std::size_t minus )
            { return ( static_cast<double>( from ) - static_cast<double>( minus ) ) / MB; };
            if ( map.Read )
            {
                bySubsystem += std::format( "\n  {:<40} {:<7} {:+9.1f} MB (VMA named tags {:.1f} - ledger {:.1f})",
                                            "ledger misses (VMA map - ledger rows)", "",
                                            signedMB( map.LedgerTags, ledgered ),
                                            static_cast<double>( map.LedgerTags ) / MB,
                                            static_cast<double>( ledgered ) / MB );
                bySubsystem += std::format( "\n  {:<40} {:<7} {:+9.1f} MB (VMA 'RDG heap' {:.1f} - heap rows {:.1f})",
                                            "RDG heaps the ResourceLedger misses", "",
                                            signedMB( map.RdgHeaps, transient ),
                                            static_cast<double>( map.RdgHeaps ) / MB,
                                            static_cast<double>( transient ) / MB );
                bySubsystem += std::format( "\n  {:<40} {:<7} {:+9.1f} MB (VMA 'RDG' {:.1f} - its ledger {:.1f})",
                                            "RDG extracted its ledger misses", "",
                                            signedMB( map.RdgExtracted, dedicatedBytes ),
                                            static_cast<double>( map.RdgExtracted ) / MB,
                                            static_cast<double>( dedicatedBytes ) / MB );
                bySubsystem += std::format( "\n  {:<40} {:<7} {:9.1f} MB", "unnamed in VMA (no creation path)", "",
                                            static_cast<double>( map.Unnamed ) / MB );
                const std::size_t mapTotal = map.LedgerTags + map.RdgHeaps + map.RdgExtracted + map.Unnamed;
                bySubsystem += std::format( "\n  {:<40} {:<7} {:9.1f} MB (VMA budget allocations {:.1f} MB)",
                                            "rows sum = VMA detailed map total", "",
                                            static_cast<double>( mapTotal ) / MB,
                                            static_cast<double>( allocated ) / MB );
            }
            else
                bySubsystem += std::format( "\n  gap rows not printed: VMA returned no detailed map (allocations "
                                            "{:.1f} MB, ledger {:.1f} MB)",
                                            static_cast<double>( allocated ) / MB,
                                            static_cast<double>( ledgered ) / MB );
            bySubsystem += map.Text;
            {
                const auto byName = dedicated.ByTag();
                for ( std::size_t i = 0; i < byName.size() && i < 12; ++i )
                    bySubsystem += std::format( "\n    RDG extracted {:<42} x{:<6} {:9.1f} MB", byName[i].Tag,
                                                byName[i].Count, static_cast<double>( byName[i].Bytes ) / MB );
            }
            // The texture streaming pool (TEX-STREAMING): what its textures hold against r.Streaming.PoolSize.
            {
                const auto& pool = GpuMemoryBudget::Get().TextureStreamingPool();
                bySubsystem += std::format(
                     "\n  {:<40} x{:<6} {:9.1f} MB resident / budget {:.1f} MB (wanted {:.1f} MB, full chains "
                     "{:.1f} MB, {} streaming)",
                     "texture streaming pool", pool.Textures.load( std::memory_order_relaxed ),
                     static_cast<double>( pool.ResidentBytes.load( std::memory_order_relaxed ) ) / MB,
                     static_cast<double>( pool.BudgetBytes.load( std::memory_order_relaxed ) ) / MB,
                     static_cast<double>( pool.WantedBytes.load( std::memory_order_relaxed ) ) / MB,
                     static_cast<double>( pool.FullChainBytes.load( std::memory_order_relaxed ) ) / MB,
                     pool.Streaming.load( std::memory_order_relaxed ) );
            }
            std::string largest;
            for ( std::size_t i = 0; i < byTag.size() && i < 25; ++i )
                largest += std::format( "\n  {:<56} x{:<6} {:9.1f} MB", byTag[i].Tag, byTag[i].Count,
                                        static_cast<double>( byTag[i].Bytes ) / MB );
            LOG_INFO( "[Memory] census at footprint peak {:.1f} MB, device memory by subsystem:{}\n largest tags:{}",
                      static_cast<double>( peak ) / MB, bySubsystem, largest );
            LOG_INFO( "[Memory] {}", MemoryReadout::Take().Report() );
            // The CPU side of the same peak: the device rows above are what the GPU allocator holds; the rest of
            // the footprint is named by the kind of region charging it.
            LOG_INFO( "[Memory] {}", Common::Utils::ReadFootprintBreakdown().Describe( peak ) );
            // MEM-BUDGET2 D4/D5: the host side by owner, the rows the profile dump prints - at every census, the
            // first one at boot included.
            for ( const std::string& row : Common::Utils::ReadHostRegions().Rows() )
                LOG_INFO( "[Memory] {}", row );
            LOG_INFO( "[Resources] {}", ResourceLedger::Report() );
            // THE HOST CENSUS (MEM-BUDGET D2, UE LLM): operator new's live bytes by the scope open at the
            // allocation (HostMemoryTag.hpp), at the same peak, and what neither it nor VMA's blocks name.
            {
                const ::Common::Memory::HostMemorySnapshot host = ::Common::Memory::ReadHostMemory();
                std::string                                rows;
                for ( std::size_t tag = 0; tag < host.Rows.size(); ++tag )
                    rows += std::format( "\n  {:<16} live {:9.1f} MB  peak {:9.1f} MB  x{}",
                                         ::Common::Memory::HostMemoryTagName(
                                              static_cast<::Common::Memory::HostMemoryTag>( tag ) ),
                                         static_cast<double>( host.Rows[tag].LiveBytes ) / MB,
                                         static_cast<double>( host.Rows[tag].PeakBytes ) / MB,
                                         host.Rows[tag].LiveCount );
                LOG_INFO( "[Memory] host census (operator new live {:.1f} MB):{}\n  not tagged = private {:.1f} MB - "
                          "tagged {:.1f} MB - VMA blocks {:.1f} MB = {:+.1f} MB (direct malloc, vendor DLL heaps, "
                          "driver, images)",
                          static_cast<double>( host.TaggedLiveBytes ) / MB, rows, static_cast<double>( peak ) / MB,
                          static_cast<double>( host.TaggedLiveBytes ) / MB, static_cast<double>( vmaBlocks ) / MB,
                          ( static_cast<double>( peak ) - static_cast<double>( host.TaggedLiveBytes ) -
                            static_cast<double>( vmaBlocks ) ) /
                               MB );
            }
        }
#endif

        if ( !debug )
            return;
        std::size_t owedCount   = 0;
        std::size_t owedBuffers = 0;
        std::size_t owedImages  = 0;
        {
            const std::lock_guard lock( m_DeletionMutex );
            owedCount   = QueuedCountLocked();
            owedBuffers = m_BufferDeletionQueue.size();
            owedImages  = m_ImageDeletionQueue.size();
        }
        LOG_DEBUG(
             "[VulkanAllocator] census: {} owed deletion(s) ({} buffer(s), {} image(s)); ledger {} object(s) "
             "{:.1f} MB;{} largest:{} grew:{}",
             owedCount, owedBuffers, owedImages, m_Ledger.LiveCount(),
             static_cast<double>( m_Ledger.LiveBytes() ) / MB, heaps, tags, grew );
    }

    void VulkanAllocator::RT_DestroyImage( VkImage image, VmaAllocation allocation, VkImageView imageView,
                                           const std::vector<VkImageView>& mipImageViews )
    {
        if ( !image || !allocation )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_ImageDeletionQueue.push_back( { image, allocation, imageView, mipImageViews, queuedFrame } );
        m_OwedBytes.fetch_add( AllocationSize( allocation ), std::memory_order_relaxed );
    }

    void VulkanAllocator::RT_DestroyFramebuffer( VkFramebuffer framebuffer )
    {
        if ( !framebuffer )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_FramebufferDeletionQueue.push_back( { framebuffer, queuedFrame } );
    }

    void VulkanAllocator::RT_DestroyRenderPass( VkRenderPass renderPass )
    {
        if ( !renderPass )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_RenderPassDeletionQueue.push_back( { renderPass, queuedFrame } );
    }

    void VulkanAllocator::RT_DestroyQueryPool( VkQueryPool queryPool )
    {
        if ( queryPool == VK_NULL_HANDLE )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_QueryPoolDeletionQueue.push_back( { queryPool, queuedFrame } );
    }

    void VulkanAllocator::RT_DestroyPipeline( VkPipeline pipeline, VkPipelineLayout layout )
    {
        if ( pipeline == VK_NULL_HANDLE && layout == VK_NULL_HANDLE )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_PipelineDeletionQueue.push_back( { pipeline, layout, queuedFrame } );
    }

    void VulkanAllocator::RT_DestroyAccelerationStructure( VkAccelerationStructureKHR accelerationStructure,
                                                           PFN_vkDestroyAccelerationStructureKHR destroy )
    {
        if ( accelerationStructure == VK_NULL_HANDLE || destroy == nullptr )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_AccelerationStructureDeletionQueue.push_back( { accelerationStructure, destroy, queuedFrame } );
    }

    void VulkanAllocator::RT_DestroyDescriptorPool( VkDescriptorPool descriptorPool )
    {
        if ( descriptorPool == VK_NULL_HANDLE )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_DescriptorPoolDeletionQueue.push_back( { descriptorPool, queuedFrame, {} } );
    }

    void VulkanAllocator::RT_DestroyLater( std::function<void()> destroy )
    {
        if ( !destroy )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_HostObjectDeletionQueue.push_back( { std::move( destroy ), queuedFrame } );
    }

    void VulkanAllocator::RT_RetireServiceObject( std::function<void()> retire )
    {
        if ( !retire )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_ServiceRetireQueue.push_back( { std::move( retire ), queuedFrame } );
    }

    std::size_t VulkanAllocator::ReleaseServiceRetirementsNow()
    {
        // TAKEN UNDER THE LOCK, RUN OUTSIDE IT (DestroyQueued's rule): a wrapper's destructor re-enters
        // RT_Destroy* for its device handles, and a retirement may retire another (a mesh holding a material).
        std::size_t released = 0;
        for ( ;; )
        {
            std::vector<HostObjectDeletionEntry> taken;
            {
                const std::lock_guard lock( m_DeletionMutex );
                m_ServiceRetireQueue.Take( []( uint64_t ) { return true; }, taken );
            }
            if ( taken.empty() )
                return released;
            for ( const HostObjectDeletionEntry& entry : taken )
            {
                entry.Destroy();
                ++released;
            }
        }
    }

    void VulkanAllocator::RT_FreeDescriptorSets( VkDescriptorPool pool, std::vector<VkDescriptorSet> sets )
    {
        if ( pool == VK_NULL_HANDLE || sets.empty() )
            return;
        const std::lock_guard lock( m_DeletionMutex );
        const uint64_t        queuedFrame = QueuedFrameLocked();
        m_DescriptorPoolDeletionQueue.push_back( { pool, queuedFrame, std::move( sets ) } );
    }

    MappedMemory VulkanAllocator::MapMemory( VmaAllocation allocation )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return MappedMemory::Refused( "the VMA allocator is not initialised" );
        if ( allocation == VK_NULL_HANDLE )
            return MappedMemory::Refused( "there is no allocation to map (a null VmaAllocation)" );

        uint8_t*       mappedMemory = nullptr;
        const VkResult mapped       = vmaMapMemory( s_VmaAllocator, allocation, (void**)&mappedMemory );
        if ( mapped != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( mapped, "vmaMapMemory", __FILE__, __LINE__ );
            LOG_ERROR( "[Allocator] vmaMapMemory failed: {}; every write through this mapping is refused.",
                       VkResultToString( mapped ) );
            return MappedMemory::Refused( fmt::format( "vmaMapMemory failed: {}", VkResultToString( mapped ) ) );
        }

        // VK_SUCCESS WITH NO ADDRESS IS STILL A FAILURE, and it has to be UNMAPPED rather than merely
        // refused: VMA counts the map, so returning here without unmapping would leak a mapping that no
        // MappedMemory owns and nothing would ever release. MappedMemory::Live refuses this case on its
        // own account too — this branch exists for the unmap, not for the refusal.
        if ( mappedMemory == nullptr )
        {
            UnmapAllocation( allocation );
            LOG_ERROR( "[Allocator] vmaMapMemory reported success and handed back no address." );
            return MappedMemory::Refused( "vmaMapMemory reported success and handed back no address" );
        }

        // THE SIZE COMES FROM THE ALLOCATION, not from whatever the caller believes it asked for. That
        // is what lets MappedMemory refuse an overrun: every one of the old memcpy sites sized its copy
        // from a width, a height and a format computed several files away from the allocation it was
        // writing into, and nothing anywhere compared the two.
        VmaAllocationInfo info{};
        vmaGetAllocationInfo( s_VmaAllocator, allocation, &info );

        // THE HEAP DECIDES WHETHER A TRANSFER MUST FLUSH. Without HOST_COHERENT a host write stays in the
        // CPU's caches until flushed and a host read can see stale lines until invalidated; with it, both
        // hooks stay null and no transfer calls into VMA.
        VkMemoryPropertyFlags properties = 0;
        vmaGetAllocationMemoryProperties( s_VmaAllocator, allocation, &properties );
        const bool coherent = ( properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ) != 0;

        return MappedMemory::Live( allocation, mappedMemory, static_cast<std::size_t>( info.size ),
                                   &VulkanAllocator::UnmapAllocation,
                                   coherent ? nullptr : &VulkanAllocator::FlushMappedRange,
                                   coherent ? nullptr : &VulkanAllocator::InvalidateMappedRange,
                                   coherent ? nullptr : &VulkanAllocator::FlushMappedRanges );
    }

    void VulkanAllocator::UnmapAllocation( void* allocation )
    {
        if ( s_VmaAllocator != VK_NULL_HANDLE )
            vmaUnmapMemory( s_VmaAllocator, static_cast<VmaAllocation>( allocation ) );
    }

    Common::BoolResultStr VulkanAllocator::FlushMappedRange( void* allocation, std::size_t offset,
                                                             std::size_t bytes )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return Common::MakeError<bool>( "a host write was not flushed: the VMA allocator is not initialised" );
        const VkResult flushed =
             vmaFlushAllocation( s_VmaAllocator, static_cast<VmaAllocation>( allocation ),
                                 static_cast<VkDeviceSize>( offset ), static_cast<VkDeviceSize>( bytes ) );
        if ( flushed != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( flushed, "vmaFlushAllocation", __FILE__, __LINE__ );
            return Common::MakeFormattedError<bool>(
                 "a host write of {} byte(s) at {} was not flushed to non-coherent memory: {}", bytes, offset,
                 VkResultToString( flushed ) );
        }
        return Common::MakeSuccess( true );
    }

    Common::BoolResultStr VulkanAllocator::FlushMappedRanges( void* const* allocations, const uint64_t* offsets,
                                                              const uint64_t* sizes, std::size_t count )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return Common::MakeError<bool>(
                 "a pass of host writes was not flushed: the VMA allocator is not initialised" );
        if ( count > std::numeric_limits<uint32_t>::max() )
            return Common::MakeFormattedError<bool>(
                 "a pass of {} host writes was not flushed: VMA takes at most {} "
                 "ranges in one call",
                 count, std::numeric_limits<uint32_t>::max() );
        std::vector<VmaAllocation> handles;
        handles.reserve( count );
        for ( std::size_t i = 0; i < count; ++i )
            handles.push_back( static_cast<VmaAllocation>( allocations[i] ) );
        const VkResult flushed =
             vmaFlushAllocations( s_VmaAllocator, static_cast<uint32_t>( count ), handles.data(), offsets, sizes );
        if ( flushed != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( flushed, "vmaFlushAllocations", __FILE__, __LINE__ );
            return Common::MakeFormattedError<bool>(
                 "a pass of {} host write(s) was not flushed to non-coherent memory: {}", count,
                 VkResultToString( flushed ) );
        }
        return Common::MakeSuccess( true );
    }

    Common::BoolResultStr VulkanAllocator::InvalidateMappedRange( void* allocation, std::size_t offset,
                                                                  std::size_t bytes )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return Common::MakeError<bool>(
                 "a host read was not invalidated: the VMA allocator is not initialised" );
        const VkResult invalidated =
             vmaInvalidateAllocation( s_VmaAllocator, static_cast<VmaAllocation>( allocation ),
                                      static_cast<VkDeviceSize>( offset ), static_cast<VkDeviceSize>( bytes ) );
        if ( invalidated != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( invalidated, "vmaInvalidateAllocation", __FILE__, __LINE__ );
            return Common::MakeFormattedError<bool>(
                 "a host read of {} byte(s) at {} was not invalidated on non-coherent memory: {}", bytes, offset,
                 VkResultToString( invalidated ) );
        }
        return Common::MakeSuccess( true );
    }

    void VulkanAllocator::ProcessDeletionQueue()
    {
        // The per-frame drain: the caller (VulkanRendererAPI::BeginFrame, after its "Wait for GPU") has begun
        // frame `current` and waited its slot's fence, the fence of frame current - framesInFlight; every entry
        // queued on that frame or earlier, by any thread, is finished with (IsRetired).
        const Engine::FrameManager& frames         = Engine::FrameManager::GetInstance();
        const uint64_t              current        = frames.GetAbsoluteFrameCount();
        const uint32_t              framesInFlight = frames.GetMaxFramesInFlight();
        // DESTROYED ON THE SUBMIT THREAD, IN QUEUE ORDER (GPUSCENE-UAF-MAC; UE: deferred deletes are flushed on the
        // RHI thread between command list submissions, VulkanRdgTransientAllocator::BeginFrameSlot does the same).
        // A retired entry is unused by every frame the fence covers, but MoltenVK encodes a command buffer inside
        // vkQueueSubmit and makes every live buffer-device-address buffer resident in each dispatch
        // (useResources): a vkDestroyBuffer / vkFreeMemory on this thread while the submit thread encodes the
        // previous frame freed an MTLBuffer that encoder had already collected (AGXG13XFamilyBuffer zombie). Run
        // after everything handed to the submit thread so far, the destruction can no longer overlap a submit.
        VulkanFrameLoop::DeferRelease(
             [this, current, framesInFlight]()
             {
                 (void)DestroyQueued( [current, framesInFlight]( uint64_t queued )
                                      { return IsRetired( queued, current, framesInFlight ); } );
             } );
        ScheduleMemorySampling();
    }

    void VulkanAllocator::ScheduleMemorySampling()
    {
        // One job at a time: a frame that finds the previous one still running leaves the sample to a later
        // frame (the census is time-gated, the scene-open window keeps its maximum).
        if ( m_SamplingInFlight.exchange( true, std::memory_order_acq_rel ) )
            return;
        const auto run = [this]() noexcept
        {
            RunMemorySampling();
            m_SamplingInFlight.store( false, std::memory_order_release );
            m_SamplingInFlight.notify_all();
        };
        if ( !Common::JobSystem::Get().Submit( run, Common::JobPriority::Background ) )
        {
            // The pool is shutting down: nothing samples any more.
            m_SamplingInFlight.store( false, std::memory_order_release );
            m_SamplingInFlight.notify_all();
        }
    }

    void VulkanAllocator::RunMemorySampling()
    {
#if DESERT_DEV_INSTRUMENTS
        SampleSceneOpen();
#endif
        LogCensusIfDue();
    }

    void VulkanAllocator::WaitMemorySampling() noexcept
    {
        m_SamplingInFlight.wait( true, std::memory_order_acquire );
    }

    std::size_t VulkanAllocator::OwedBytes() const
    {
        // The sum kept beside the buffer and image queues (m_OwedBytes), not a walk of them: one source for the
        // scene-open peak, the census and the memory window.
        return static_cast<std::size_t>( m_OwedBytes.load( std::memory_order_relaxed ) );
    }

    void VulkanAllocator::LogSceneOpenPeak( std::string_view when ) const
    {
        constexpr double MB = 1024.0 * 1024.0;
        LOG_INFO( "[Memory] scene open #{} '{}' peak {:.0f} MB, owed {:.1f} MB{}", m_SceneOpenIndex, m_SceneOpenName,
                  static_cast<double>( m_SceneOpenPeak ) / MB, static_cast<double>( m_SceneOpenOwedAtPeak ) / MB,
                  when );
    }

    void VulkanAllocator::BeginSceneOpen( std::string_view scene )
    {
        const std::scoped_lock sampling( m_SamplingMutex );
        if ( m_SceneOpenIndex > 0 )
            LogSceneOpenPeak( " (window closed: the next open starts)" );
        const uint64_t now      = Common::Utils::ReadProcessFootprint().Physical;
        ++m_SceneOpenIndex;
        m_SceneOpenName       = std::string( scene );
        m_SceneOpenPeak       = now;
        m_SceneOpenOwedAtPeak = OwedBytes();
        m_SceneOpenPeakLogged = now;
        // The full subsystem census reports again from here: a second open below the run's first peak is
        // otherwise never written (FIELD-MEM p3).
        m_CensusPeakReported = now;
        LogSceneOpenPeak( " (window opened)" );
    }

    void VulkanAllocator::SampleSceneOpen()
    {
        const std::scoped_lock sampling( m_SamplingMutex );
        if ( m_SceneOpenIndex == 0 || s_VmaAllocator == VK_NULL_HANDLE )
            return;
        const uint64_t now = Common::Utils::ReadProcessFootprint().Physical;
        if ( now <= m_SceneOpenPeak )
            return;
        m_SceneOpenPeak       = now;
        m_SceneOpenOwedAtPeak = OwedBytes();
        // One line per 16 MB of climb: the last line of a window is its peak to within one step, and the
        // closing line (next BeginSceneOpen) carries the exact value.
        constexpr uint64_t kStep = 16ull * 1024ull * 1024ull;
        if ( now >= m_SceneOpenPeakLogged + kStep )
        {
            m_SceneOpenPeakLogged = now;
            LogSceneOpenPeak( "" );
        }
    }

    std::size_t VulkanAllocator::DrainDeletionQueue()
    {
        // WHY AN UNCONDITIONAL DRAIN EXISTS AT ALL, in the numbers that produced it. ProcessDeletionQueue
        // above is reached from exactly one place — VulkanRendererAPI::BeginFrame — so it runs only while
        // frames run. Shutdown releases the whole content of the engine AFTER the last frame: Renderer::Shutdown
        // clears every resource service, the scene renderers drop their passes and the swapchain gives its
        // capture buffer back, and every one of those calls RT_Destroy*, which QUEUES. Nothing ever came
        // back to drain it, so all of it was still queued when vkDestroyDevice ran: 6 370 of the 6 599
        // objects the validation layer reported leaking on a normal close, VkBuffer alone being 5 716.
        //
        // The frame condition is dropped deliberately rather than approximated with "any frame": there is
        // no next frame to wait for, and the caller has already idled the device, so every entry here is
        // finished with by construction.
        // REPEATED UNTIL A PASS FINDS NOTHING: a host-object destroy may queue further objects, which the pass
        // that ran it no longer takes (DestroyQueued takes under its lock, then destroys).
        std::size_t total = 0;
        for ( std::size_t pass = DestroyQueued( []( uint64_t ) { return true; } ); pass > 0;
              pass             = DestroyQueued( []( uint64_t ) { return true; } ) )
            total += pass;
        return total;
    }

    uint64_t VulkanAllocator::QueuedFrameLocked() const
    {
        if ( m_UnreadReleaseThread != std::thread::id{} && m_UnreadReleaseThread == std::this_thread::get_id() )
            return m_UnreadReleaseFrame;
        return Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
    }

    Graphic::UnreadRelease VulkanAllocator::ReleaseUnreadNow( const std::function<void()>& release )
    {
        // WHY current - 1 AND NOT "EVERYTHING" (DrainDeletionQueue). The device idles first: every SUBMITTED frame
        // is finished. But the current frame is not submitted: another view of it may have recorded already (a
        // reflection capture before the main view) with an object its owner dropped since, queued at `current`.
        // That entry must wait for the per-frame drain. What @p release drops the caller proves unread by any
        // recording of the current frame (UnreadRelease.hpp), so it is tagged as queued by the frame before -
        // finished, by the idle - and destroyed here with everything older.
        Graphic::UnreadRelease result;
        result.OwedBefore = m_OwedBytes.load( std::memory_order_relaxed );
        if ( Graphic::DeviceLost::AllowWork() )
            EngineContext::GetInstance().GetDevice()->WaitIdle();
        const uint64_t current   = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        const uint64_t lastFrame = current > 0 ? current - 1 : 0;
        const auto     tagThread = [this, lastFrame]( std::thread::id thread )
        {
            const std::lock_guard lock( m_DeletionMutex );
            m_UnreadReleaseThread = thread;
            m_UnreadReleaseFrame  = lastFrame;
        };
        tagThread( std::this_thread::get_id() );
        release();
        tagThread( std::thread::id{} );
        // On the submit thread, in queue order (ProcessDeletionQueue has why), tagged too: a host-object destroy
        // there queues further objects, which the next pass must take. Repeated until a pass finds nothing.
        std::size_t destroyed = 0;
        VulkanFrameLoop::DeferRelease(
             [this, lastFrame, &destroyed, &tagThread]()
             {
                 tagThread( std::this_thread::get_id() );
                 const auto take = [lastFrame]( uint64_t queued ) { return queued <= lastFrame; };
                 for ( std::size_t pass = DestroyQueued( take ); pass > 0; pass = DestroyQueued( take ) )
                     destroyed += pass;
                 tagThread( std::thread::id{} );
             } );
        VulkanFrameLoop::DrainSubmitThread();
        result.Destroyed = destroyed;
        result.OwedAfter = m_OwedBytes.load( std::memory_order_relaxed );
        return result;
    }

    template <typename TakeFrame>
    std::size_t VulkanAllocator::DestroyQueued( const TakeFrame& takeFrame )
    {
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return 0;

        VkDevice device = m_Device;
        if ( device == VK_NULL_HANDLE )
            return 0;

        // TAKE UNDER THE LOCK, DESTROY OUTSIDE IT. Every entry @p takeFrame retires (IsRetired per frame) is
        // moved out of its queue while m_DeletionMutex is held; nothing is destroyed until it is released. A
        // loader thread queuing meanwhile lands in the queue for a later pass, and a host-object destroy that
        // queues again (below) re-enters RT_Destroy* without the lock held. Only the retiring buckets are
        // touched (DeletionRing): nothing is moved or allocated for an entry that stays queued.
        const auto take = [&takeFrame]<typename Entry>( DeletionRing<Entry>& queue )
        {
            std::vector<Entry> taken;
            queue.Take( takeFrame, taken );
            return taken;
        };

        std::vector<AccelerationStructureDeletionEntry> accelerationStructures;
        std::vector<BufferDeletionEntry>                buffers;
        std::vector<ImageDeletionEntry>                 images;
        std::vector<FramebufferDeletionEntry>           framebuffers;
        std::vector<RenderPassDeletionEntry>            renderPasses;
        std::vector<HostObjectDeletionEntry>            hostObjects;
        std::vector<QueryPoolDeletionEntry>             queryPools;
        std::vector<PipelineDeletionEntry>              pipelines;
        std::vector<DescriptorPoolDeletionEntry>        descriptorPools;
        {
            const std::lock_guard lock( m_DeletionMutex );
            accelerationStructures = take( m_AccelerationStructureDeletionQueue );
            buffers                = take( m_BufferDeletionQueue );
            images                 = take( m_ImageDeletionQueue );
            framebuffers           = take( m_FramebufferDeletionQueue );
            renderPasses           = take( m_RenderPassDeletionQueue );
            hostObjects            = take( m_HostObjectDeletionQueue );
            m_ServiceRetireQueue.Take( takeFrame, hostObjects );
            queryPools             = take( m_QueryPoolDeletionQueue );
            pipelines              = take( m_PipelineDeletionQueue );

            // Destroying a pool frees every set still in it. A free of that pool's sets queued AFTER the destroy
            // (taken now, later in queue order) or on a frame not yet retired (still queued)
            // would then name dead handles - and a pool handle the driver hands out again: both are dropped with
            // the pool here, under the lock, before any other thread can queue against a reused handle.
            const std::vector<DescriptorPoolDeletionEntry> takenPools = take( m_DescriptorPoolDeletionQueue );
            std::vector<VkDescriptorPool>                  destroyedPools;
            const auto destroyedAlready = [&destroyedPools]( VkDescriptorPool pool )
            { return std::find( destroyedPools.begin(), destroyedPools.end(), pool ) != destroyedPools.end(); };
            for ( const DescriptorPoolDeletionEntry& entry : takenPools )
            {
                if ( !entry.Sets.empty() && destroyedAlready( entry.DescriptorPool ) )
                    continue;
                if ( entry.Sets.empty() )
                    destroyedPools.push_back( entry.DescriptorPool );
                descriptorPools.push_back( entry );
            }
            m_DescriptorPoolDeletionQueue.EraseIf(
                 [&destroyedAlready]( const DescriptorPoolDeletionEntry& entry )
                 { return !entry.Sets.empty() && destroyedAlready( entry.DescriptorPool ); } );
        }

        std::size_t destroyed = 0;
        // FIRST: an acceleration structure is destroyed before the buffer it lives in (queued on the same frame).
        for ( const AccelerationStructureDeletionEntry& entry : accelerationStructures )
        {
            entry.Destroy( device, entry.AccelerationStructure, nullptr );
            ++destroyed;
        }

        for ( const BufferDeletionEntry& entry : buffers )
        {
            m_OwedBytes.fetch_sub( AllocationSize( entry.Allocation ), std::memory_order_relaxed );
            m_Ledger.Release( LedgerKey( entry.Allocation ) );
            vmaDestroyBuffer( s_VmaAllocator, entry.Buffer, entry.Allocation );
            ++destroyed;
        }

        for ( const ImageDeletionEntry& entry : images )
        {
            if ( entry.ImageView != VK_NULL_HANDLE )
                vkDestroyImageView( device, entry.ImageView, nullptr );
            for ( VkImageView view : entry.MipImageViews )
                vkDestroyImageView( device, view, nullptr );

            m_OwedBytes.fetch_sub( AllocationSize( entry.Allocation ), std::memory_order_relaxed );
            m_Ledger.Release( LedgerKey( entry.Allocation ) );
            vmaDestroyImage( s_VmaAllocator, entry.Image, entry.Allocation );
            ++destroyed;
        }

        for ( const FramebufferDeletionEntry& entry : framebuffers )
        {
            vkDestroyFramebuffer( device, entry.Framebuffer, nullptr );
            ++destroyed;
        }

        for ( const RenderPassDeletionEntry& entry : renderPasses )
        {
            vkDestroyRenderPass( device, entry.RenderPass, nullptr );
            ++destroyed;
        }

        // The call may queue further destructions: they are tagged with the frame current now and are
        // retired framesInFlight frames later (DrainDeletionQueue repeats until nothing is left).
        for ( const HostObjectDeletionEntry& entry : hostObjects )
        {
            entry.Destroy();
            ++destroyed;
        }

        for ( const QueryPoolDeletionEntry& entry : queryPools )
        {
            vkDestroyQueryPool( device, entry.QueryPool, nullptr );
            ++destroyed;
        }

        for ( const PipelineDeletionEntry& entry : pipelines )
        {
            if ( entry.Pipeline != VK_NULL_HANDLE )
                vkDestroyPipeline( device, entry.Pipeline, nullptr );
            if ( entry.Layout != VK_NULL_HANDLE )
                vkDestroyPipelineLayout( device, entry.Layout, nullptr );
            ++destroyed;
        }

        for ( const DescriptorPoolDeletionEntry& entry : descriptorPools )
        {
            if ( !entry.Sets.empty() )
                vkFreeDescriptorSets( device, entry.DescriptorPool, static_cast<uint32_t>( entry.Sets.size() ),
                                      entry.Sets.data() );
            else
                vkDestroyDescriptorPool( device, entry.DescriptorPool, nullptr );
            ++destroyed;
        }

        return destroyed;
    }

    std::size_t VulkanAllocator::QueuedCount() const
    {
        const std::lock_guard lock( m_DeletionMutex );
        return QueuedCountLocked();
    }

    Common::ResultStr<std::vector<NamedAllocations>> VulkanAllocator::AllocationsByName() const
    {
        using Rows = std::vector<NamedAllocations>;
        if ( s_VmaAllocator == VK_NULL_HANDLE )
            return Common::MakeError<Rows>( "no device allocator to walk" );
        std::optional<Rows> rows = CollectByName( s_VmaAllocator );
        if ( !rows )
            return Common::MakeError<Rows>( "vmaBuildStatsString returned no detailed map" );
        // The ledgers are read AFTER the walk: every creation path names its allocation (vmaSetAllocationName)
        // before it records the ledger row, so a name the walk saw is already in its ledger by now - unless the
        // allocation was destroyed in between, and then its row is gone from VMA too.
        std::unordered_set<std::string> tags;
        for ( const AllocationLedger::TagTotal& total : m_Ledger.ByTag() )
            tags.insert( total.Tag );
        // RdgDedicatedLedger records the bare resource name; VMA holds it as "RDG <resource>".
        std::unordered_set<std::string> rdgResources;
        for ( const AllocationLedger::TagTotal& total : RdgDedicatedLedger().ByTag() )
            rdgResources.insert( total.Tag );
        constexpr std::string_view kRdgPrefix     = "RDG ";
        constexpr std::string_view kRdgHeapPrefix = "RDG heap ";
        for ( NamedAllocations& row : *rows )
        {
            if ( row.Class == AllocationNameClass::Unnamed )
                continue;
            const std::string_view name = row.Name;
            if ( tags.contains( row.Name ) )
                row.Class = AllocationNameClass::TagLedger;
            else if ( name.starts_with( kRdgHeapPrefix ) ||
                      ( name.starts_with( kRdgPrefix ) &&
                        rdgResources.contains( std::string( name.substr( kRdgPrefix.size() ) ) ) ) )
                row.Class = AllocationNameClass::RenderGraph;
        }
        return Common::MakeSuccess( std::move( *rows ) );
    }

    std::size_t VulkanAllocator::QueuedCountLocked() const
    {
        return m_BufferDeletionQueue.size() + m_ImageDeletionQueue.size() + m_FramebufferDeletionQueue.size() +
               m_RenderPassDeletionQueue.size() + m_QueryPoolDeletionQueue.size() +
               m_PipelineDeletionQueue.size() + m_AccelerationStructureDeletionQueue.size() +
               m_DescriptorPoolDeletionQueue.size() + m_HostObjectDeletionQueue.size() +
               m_ServiceRetireQueue.size();
    }

    VulkanAllocator::~VulkanAllocator()
    {
        // SAYS SO RATHER THAN DESTROYING. By the time this runs the VkDevice may already be gone — the
        // context is the last of Application's three members to die — so destroying anything here is the
        // very fault this file's drain exists to prevent. What a destructor CAN do is refuse to be silent:
        // a non-empty queue at this point means the teardown path in VulkanLogicalDevice::Destroy did not
        // run, and that is the state in which the validation layer reported 6 599 leaked objects with
        // nothing in the engine's own log to explain them.
        const std::size_t stranded = QueuedCount();
        if ( stranded > 0 )
        {
            LOG_ERROR( "[Allocator] {} deferred GPU object(s) were still queued when the allocator was "
                       "destroyed; VulkanLogicalDevice::Destroy did not drain them and the device has "
                       "already taken them with it.",
                       stranded );
        }
    }

} // namespace Desert::Graphic::API::Vulkan

// The two allocator reads MemoryReadout.hpp declares: defined here, the one file that sees the allocator.
namespace Desert::Graphic
{
    AllocatorTotals ReadAllocatorTotals()
    {
        const VmaAllocator allocator = API::Vulkan::s_VmaAllocator;
        if ( allocator == VK_NULL_HANDLE )
            return {};
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties( allocator, &props );
        if ( props == nullptr )
            return {};
        // vmaGetHeapBudgets reads VMA's own per-heap counters (no walk, no driver call unless the budget is
        // stale): the same sums the census prints, every heap, so `vma` is every byte the allocator placed.
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
        vmaGetHeapBudgets( allocator, budgets.data() );
        AllocatorTotals totals{ .Known = true };
        for ( uint32_t heap = 0; heap < props->memoryHeapCount; ++heap )
        {
            totals.Allocated += budgets[heap].statistics.allocationBytes;
            totals.Blocks += budgets[heap].statistics.blockBytes;
        }
        totals.Owed = API::Vulkan::VulkanAllocator::Current().OwedBytes();
        return totals;
    }

    Common::ResultStr<std::array<uint64_t, kMemoryOwnerCount>> ReadAllocatorOwners()
    {
        using Owners = std::array<uint64_t, kMemoryOwnerCount>;
        const VmaAllocator allocator = API::Vulkan::s_VmaAllocator;
        if ( allocator == VK_NULL_HANDLE )
            return Common::MakeError<Owners>( "no device allocator to walk" );
        // The palette's log (VulkanAllocator::AllocationsByName) walks the same rows: its owner totals are these.
        const std::optional<std::vector<API::Vulkan::NamedAllocations>> rows =
             API::Vulkan::CollectByName( allocator );
        if ( !rows )
            return Common::MakeError<Owners>( "vmaBuildStatsString returned no detailed map" );
        Owners owners{};
        for ( const API::Vulkan::NamedAllocations& row : *rows )
            owners[static_cast<std::size_t>( row.Owner )] += row.Bytes;
        return Common::MakeSuccess( owners );
    }

    UnreadRelease ReleaseUnreadNow( const std::function<void()>& release )
    {
        return API::Vulkan::VulkanAllocator::Current().ReleaseUnreadNow( release );
    }
} // namespace Desert::Graphic
