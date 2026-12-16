#include <Engine/Graphic/API/Vulkan/VulkanRdgTransient.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp>
#include <format>

#include <algorithm>
#include <iterator>

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        // The allocation name of a heap of the set: MemoryWindow.hpp's kMemoryOwnerParts maps "RDG heap" to the
        // RdgHeaps row; the class tells the census which kind of transient holds the bytes.
        const char* HeapName( const RDG::MemoryClass memoryClass )
        {
            switch ( memoryClass )
            {
                case RDG::MemoryClass::Texture:
                    return "RDG heap texture";
                case RDG::MemoryClass::Buffer:
                    return "RDG heap buffer";
                case RDG::MemoryClass::Count:
                    break;
            }
            return "RDG heap unknown class";
        }
    } // namespace

    VulkanRdgTransientAllocator::VulkanRdgTransientAllocator( const VulkanRdgDevice& device, uint32_t frameSlots )
         : m_Device( device ), m_Slots( std::max( 1u, frameSlots ) )
    {
    }

    VulkanRdgTransientAllocator::~VulkanRdgTransientAllocator()
    {
        // The owner destroys the allocator after the device went idle (like VulkanRdgPool). Resources before
        // memory: nothing may stay bound to memory that is freed.
        for ( Slot& slot : m_Slots )
        {
            slot.Graphs.clear();
            slot.RetiredTextures.clear();
            slot.RetiredBuffers.clear();
            for ( const Heap& retired : slot.RetiredHeaps )
                vmaFreeMemory( m_Device.Allocator, retired.Memory );
            slot.RetiredHeaps.clear();
        }
        for ( const SharedHeap& shared : m_Shared )
        {
            if ( shared.Held.Memory != nullptr )
                vmaFreeMemory( m_Device.Allocator, shared.Held.Memory );
        }
        m_Shared.clear();
    }

    void VulkanRdgTransientAllocator::Release( Slot& slot, GraphHeaps& graph )
    {
        // The bytes are the set's: only what this graph placed in them goes.
        for ( uint32_t heap = 0; heap < graph.SharedIndex.size(); ++heap )
            RetirePlaced( slot, graph, heap );
        graph.SharedIndex.clear();
    }

    void VulkanRdgTransientAllocator::RetireShared( uint32_t index )
    {
        // Every slot's graphs placed resources in it; the current slot's next BeginFrameSlot destroys them all
        // (the frames of the other slots that recorded them are earlier, and complete by then).
        Slot& current = m_Slots[m_Slot];
        for ( Slot& slot : m_Slots )
        {
            for ( GraphHeaps& graph : slot.Graphs )
            {
                for ( uint32_t heap = 0; heap < graph.SharedIndex.size(); ++heap )
                {
                    if ( graph.SharedIndex[heap] == index )
                        RetirePlaced( current, graph, heap );
                }
            }
        }
        SharedHeap& shared = m_Shared[index];
        if ( shared.Held.Memory != nullptr )
            current.RetiredHeaps.push_back( std::move( shared.Held ) );
        shared.Held.Memory     = nullptr;
        shared.Held.Ledger     = ResourceOwnership{};
        shared.OversizedFrames = 0;
    }

    void VulkanRdgTransientAllocator::RetirePlaced( Slot& slot, GraphHeaps& graph, uint32_t heap )
    {
        // The resources bound to the heap live until the slot's next BeginFrameSlot (a recorded command or a
        // graph's physical reference may still name them).
        for ( PlacedTexture& placed : graph.Textures )
        {
            if ( placed.Heap == heap )
                slot.RetiredTextures.push_back( std::move( placed.Resource ) );
        }
        for ( PlacedBuffer& placed : graph.Buffers )
        {
            if ( placed.Heap == heap )
                slot.RetiredBuffers.push_back( std::move( placed.Resource ) );
        }
        std::erase_if( graph.Textures, [&]( const PlacedTexture& placed ) { return placed.Heap == heap; } );
        std::erase_if( graph.Buffers, [&]( const PlacedBuffer& placed ) { return placed.Heap == heap; } );
    }

    void VulkanRdgTransientAllocator::DeclareToBudget()
    {
        // One frame's worth: the largest want of every key, summed, over the last recorded frames. An idle frame
        // (no graph recorded) wants nothing and is not one of them.
        if ( m_Recorded )
        {
            uint64_t wanted = 0;
            for ( const SharedHeap& shared : m_Shared )
                wanted += shared.WantThisFrame;
            m_PlacedBytes[m_PlacedFrame++ % kPlacedFrames] = wanted;
        }
        const uint64_t minimum = *std::max_element( m_PlacedBytes.begin(), m_PlacedBytes.end() );
        m_Budget.Declare( minimum, minimum, GetStats().ReservedBytes );
        // Below its grant the set gives up what the plans leave unused at once, idle frames included; while only
        // another client waits, it gives it up faster on recorded frames, and an idle frame still keeps the set.
        m_GrantBelow = m_Budget.Grant() < minimum;
        m_Latency    = m_GrantBelow || m_Budget.OthersWait() ? kPressureLatency : kGarbageCollectLatency;
    }

    void VulkanRdgTransientAllocator::BeginFrameSlot( uint32_t slot )
    {
        m_Slot        = slot % static_cast<uint32_t>( m_Slots.size() );
        m_Begun       = true;
        m_Current     = -1;
        Slot& current = m_Slots[m_Slot];
        DeclareToBudget(); // before the wants of the frame it counts are reset below
        // The caller waited for this slot's previous submission: what it retired is unused now. DESTROYED ON THE
        // SUBMIT THREAD (VK-SUBMIT-THREAD; UE: the RHI's deferred deletion queue): the render thread only moves
        // the handles into one batch, and the vkDestroy* / vmaFreeMemory calls run there, after everything
        // handed to that thread so far. Resources before memory. VMA and the ledgers lock themselves; nothing in
        // the batch is reachable from the slot any more.
        struct SlotGarbage
        {
            std::vector<std::shared_ptr<VulkanRdgTexture>> Textures;
            std::vector<std::shared_ptr<VulkanRdgBuffer>>  Buffers;
            std::vector<Heap>                              Heaps; // memory freed after the resources
        };
        SlotGarbage garbage;
        garbage.Textures.swap( current.RetiredTextures );
        garbage.Buffers.swap( current.RetiredBuffers );
        garbage.Heaps.swap( current.RetiredHeaps );
        // What this slot's previous frame recorded decides which of its placed resources stay; a slot whose
        // previous frame recorded no graph keeps them for its next graphs.
        if ( current.Recorded )
        {
            // A graph this slot's previous frame did not record has nothing in flight: its resources go.
            std::erase_if( current.Graphs,
                           [&]( GraphHeaps& graph )
                           {
                               if ( graph.UsedThisFrame )
                                   return false;
                               Release( current, graph );
                               return true;
                           } );
            garbage.Textures.insert( garbage.Textures.end(),
                                     std::make_move_iterator( current.RetiredTextures.begin() ),
                                     std::make_move_iterator( current.RetiredTextures.end() ) );
            garbage.Buffers.insert( garbage.Buffers.end(),
                                    std::make_move_iterator( current.RetiredBuffers.begin() ),
                                    std::make_move_iterator( current.RetiredBuffers.end() ) );
            current.RetiredTextures.clear();
            current.RetiredBuffers.clear();
            for ( GraphHeaps& graph : current.Graphs )
            {
                // A placed resource the previous frame's plan did not use belongs to a changed plan: its handle
                // goes to the batch, its entry goes.
                for ( PlacedTexture& placed : graph.Textures )
                {
                    if ( !placed.UsedThisFrame )
                        garbage.Textures.push_back( std::move( placed.Resource ) );
                }
                for ( PlacedBuffer& placed : graph.Buffers )
                {
                    if ( !placed.UsedThisFrame )
                        garbage.Buffers.push_back( std::move( placed.Resource ) );
                }
                std::erase_if( graph.Textures,
                               []( const PlacedTexture& placed ) { return !placed.UsedThisFrame; } );
                std::erase_if( graph.Buffers, []( const PlacedBuffer& placed ) { return !placed.UsedThisFrame; } );
                for ( PlacedTexture& placed : graph.Textures )
                    placed.UsedThisFrame = false;
                for ( PlacedBuffer& placed : graph.Buffers )
                    placed.UsedThisFrame = false;
                graph.UsedThisFrame = false;
            }
        }
        current.Recorded = false;
        // A heap whose key the previous frame's graphs wanted at most half of (or not at all) for m_Latency
        // counted frames leaves the set (the next want allocates one of its size). A frame counts when a graph
        // was recorded in it, or while the budget grants less than the set needs: an idle editor frame keeps the
        // set as it is (D9).
        const bool counted = m_Recorded || m_GrantBelow;
        for ( uint32_t index = 0; index < m_Shared.size(); ++index )
        {
            SharedHeap& shared = m_Shared[index];
            if ( counted && shared.Held.Memory != nullptr )
            {
                const bool oversized   = shared.WantThisFrame <= shared.Held.Desc.Bytes / 2;
                shared.OversizedFrames = oversized ? shared.OversizedFrames + 1 : 0;
                if ( shared.OversizedFrames > m_Latency )
                    RetireShared( index ); // into this slot, after the batch: freed at its next BeginFrameSlot
            }
            shared.WantThisFrame = 0;
        }
        m_Recorded = false;

        if ( garbage.Textures.empty() && garbage.Buffers.empty() && garbage.Heaps.empty() )
            return; // a steady frame retires nothing and allocates nothing here
        auto batch = std::make_shared<SlotGarbage>( std::move( garbage ) );
        VulkanFrameLoop::DeferRelease(
             [batch, allocator = m_Device.Allocator]()
             {
                 batch->Textures.clear();
                 batch->Buffers.clear();
                 for ( const Heap& heap : batch->Heaps )
                     vmaFreeMemory( allocator, heap.Memory ); // its row closes as the heap goes, just below
                 batch->Heaps.clear();
             } );
    }

    Common::BoolResultStr VulkanRdgTransientAllocator::AllocateHeap( const RDG::TransientHeapDesc& desc,
                                                                     Heap&                         out ) const
    {
        // One vkAllocateMemory per heap (dedicated): the heap is the unit the plan's offsets are relative to.
        VkMemoryRequirements requirements{};
        requirements.size           = desc.Bytes;
        requirements.alignment      = std::max<uint64_t>( 1, desc.Alignment );
        requirements.memoryTypeBits = desc.MemoryTypeBits;
        VmaAllocationCreateInfo create{};
        create.flags          = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        create.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        Heap              heap;
        VmaAllocationInfo info{};
        const VkResult    result =
             vmaAllocateMemory( m_Device.Allocator, &requirements, &create, &heap.Memory, &info );
        if ( result != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "transient heap of {} bytes (memory types {:#x}): "
                                                     "vmaAllocateMemory failed ({})",
                                                     desc.Bytes, desc.MemoryTypeBits, static_cast<int>( result ) );
        // The census's detailed map (VulkanAllocator) and the memory window split the heaps by this name.
        vmaSetAllocationName( m_Device.Allocator, heap.Memory, HeapName( desc.Class ) );
        heap.Desc       = desc;
        heap.MemoryType = info.memoryType;
        // Graph execution runs outside every attribution scope, and the heap serves every view's graph: the
        // device owns it.
        heap.Ledger =
             ResourceOwnership::Take( ResourceKind::TransientHeap, static_cast<std::size_t>( info.size ) );
        heap.Ledger.Claim( ResourceOwner::Device );
        out = std::move( heap );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr
    VulkanRdgTransientAllocator::ReserveHeaps( std::string_view                        graph,
                                               std::span<const RDG::TransientHeapDesc> heaps )
    {
        // The set's bytes held an earlier graph: only a caller told to record the reuse barrier may take them.
        if ( m_SharedUsed )
            return Common::MakeFormattedError( "graph '{}': the transient set was used by an earlier graph, and "
                                               "ReserveHeaps cannot ask for the reuse barrier (ReserveGraphHeaps)",
                                               graph );
        const Common::ResultStr<bool> reserved = ReserveGraphHeaps( graph, heaps );
        if ( !reserved )
            return Common::MakeFormattedError( "{}", reserved.GetError() );
        return Common::MakeSuccess( true );
    }

    Common::ResultStr<bool>
    VulkanRdgTransientAllocator::ReserveGraphHeaps( std::string_view                        graph,
                                                    std::span<const RDG::TransientHeapDesc> heaps )
    {
        if ( !m_Begun )
            return Common::MakeFormattedError<bool>( "graph '{}': BeginFrameSlot was never called", graph );
        if ( m_Current >= 0 )
            return Common::MakeFormattedError<bool>( "graph '{}': graph '{}' did not end (EndGraph)", graph,
                                                     m_Slots[m_Slot].Graphs[m_Current].Graph );
        Slot&        slot  = m_Slots[m_Slot];
        const auto   found = std::find_if( slot.Graphs.begin(), slot.Graphs.end(), [&]( const GraphHeaps& entry )
                                           { return entry.Graph == graph && !entry.UsedThisFrame; } );
        const size_t index = static_cast<size_t>( found - slot.Graphs.begin() );
        if ( found == slot.Graphs.end() )
            slot.Graphs.push_back( GraphHeaps{ .Graph = std::string( graph ) } );
        GraphHeaps& entry   = slot.Graphs[index];
        entry.UsedThisFrame = true;
        slot.Recorded       = true;
        m_Recorded          = true;
        const bool barrier  = m_SharedUsed;
        if ( auto reserved = ReserveShared( entry, heaps ); !reserved )
            return Common::MakeFormattedError<bool>( "{}", reserved.GetError() );
        m_SharedUsed = true;
        m_Current    = static_cast<int32_t>( index );
        return Common::MakeSuccess( barrier );
    }

    Common::BoolResultStr
    VulkanRdgTransientAllocator::ReserveShared( GraphHeaps& entry, std::span<const RDG::TransientHeapDesc> heaps )
    {
        Slot& slot = m_Slots[m_Slot];
        // The plan has fewer heaps than last time: what was placed in the others goes.
        for ( auto extra = static_cast<uint32_t>( heaps.size() ); extra < entry.SharedIndex.size(); ++extra )
            RetirePlaced( slot, entry, extra );
        entry.SharedIndex.resize( std::min( entry.SharedIndex.size(), heaps.size() ) );
        for ( uint32_t i = 0; i < heaps.size(); ++i )
        {
            const RDG::TransientHeapDesc& want = heaps[i];
            if ( want.Bytes == 0 )
                return Common::MakeFormattedError( "graph '{}': transient heap {} is empty", entry.Graph, i );
            // The key: the n-th heap of this class and memory types in the plan.
            uint32_t ordinal = 0;
            for ( uint32_t earlier = 0; earlier < i; ++earlier )
            {
                if ( heaps[earlier].Class == want.Class && heaps[earlier].MemoryTypeBits == want.MemoryTypeBits )
                    ++ordinal;
            }
            auto found = std::find_if( m_Shared.begin(), m_Shared.end(),
                                       [&]( const SharedHeap& shared )
                                       {
                                           return shared.Class == want.Class &&
                                                  shared.MemoryTypeBits == want.MemoryTypeBits &&
                                                  shared.Ordinal == ordinal;
                                       } );
            if ( found == m_Shared.end() )
            {
                m_Shared.push_back( SharedHeap{ .Class           = want.Class,
                                                .MemoryTypeBits  = want.MemoryTypeBits,
                                                .Ordinal         = ordinal,
                                                .Held            = {},
                                                .WantThisFrame   = 0,
                                                .OversizedFrames = 0 } );
                found = m_Shared.end() - 1;
            }
            const auto  shared = static_cast<uint32_t>( found - m_Shared.begin() );
            SharedHeap& held   = m_Shared[shared];
            held.WantThisFrame = std::max( held.WantThisFrame, want.Bytes );
            // The plan's heap i moved to another heap of the set: what this graph placed for heap i is in other
            // bytes.
            if ( i < entry.SharedIndex.size() && entry.SharedIndex[i] != shared )
                RetirePlaced( slot, entry, i );
            const bool fits = held.Held.Memory != nullptr && held.Held.Desc.Bytes >= want.Bytes &&
                              held.Held.Desc.Alignment >= want.Alignment &&
                              ( want.MemoryTypeBits & ( 1u << held.Held.MemoryType ) ) != 0;
            if ( !fits )
            {
                // Grown: every slot's resources in the old bytes go with them (RetireShared), at this slot's next
                // BeginFrameSlot - the earlier graphs of this frame and of the frames in flight still read them.
                if ( held.Held.Memory != nullptr )
                    RetireShared( shared );
                RDG::TransientHeapDesc desc = want;
                desc.Bytes                  = held.WantThisFrame; // the largest this frame's graphs asked for
                Heap allocated;
                if ( const Common::BoolResultStr made = AllocateHeap( desc, allocated ); !made )
                    return Common::MakeFormattedError( "graph '{}': {}", entry.Graph, made.GetError() );
                held.Held = std::move( allocated );
            }
            if ( i < entry.SharedIndex.size() )
                entry.SharedIndex[i] = shared;
            else
                entry.SharedIndex.push_back( shared );
        }
        return BOOLSUCCESS;
    }

    Common::ResultStr<const VulkanRdgTransientAllocator::Heap*>
    VulkanRdgTransientAllocator::OpenHeap( const RDG::Allocation& allocation, RDG::MemoryClass memoryClass,
                                           std::string_view name ) const
    {
        using Out = const Heap*;
        if ( m_Current < 0 )
            return Common::MakeFormattedError<Out>( "'{}': placed outside ReserveHeaps .. EndGraph", name );
        const Slot&       slot  = m_Slots[m_Slot];
        const GraphHeaps& graph = slot.Graphs[m_Current];
        if ( allocation.Heap >= graph.SharedIndex.size() )
            return Common::MakeFormattedError<Out>( "'{}': heap {} of {} in graph '{}'", name, allocation.Heap,
                                                    graph.SharedIndex.size(), graph.Graph );
        const Heap& heap = m_Shared[graph.SharedIndex[allocation.Heap]].Held;
        if ( heap.Memory == nullptr )
            return Common::MakeFormattedError<Out>( "'{}': heap {} of graph '{}' holds no memory", name,
                                                    allocation.Heap, graph.Graph );
        if ( heap.Desc.Class != allocation.Class || allocation.Class != memoryClass )
            return Common::MakeFormattedError<Out>( "'{}': its memory class differs from heap {}'s", name,
                                                    allocation.Heap );
        if ( allocation.Offset + allocation.Size > heap.Desc.Bytes )
            return Common::MakeFormattedError<Out>( "'{}': bytes [{}, +{}) outside heap {} of {} bytes", name,
                                                    allocation.Offset, allocation.Size, allocation.Heap,
                                                    heap.Desc.Bytes );
        return Common::MakeSuccess( &heap );
    }

    Common::ResultStr<std::shared_ptr<RDG::IPhysicalTexture>>
    VulkanRdgTransientAllocator::PlaceTexture( const RDG::Allocation& allocation, const RDG::TextureDesc& desc,
                                               uint32_t accessMask, std::string_view name )
    {
        using Out                                 = std::shared_ptr<RDG::IPhysicalTexture>;
        const Common::ResultStr<const Heap*> heap = OpenHeap( allocation, RDG::MemoryClass::Texture, name );
        if ( !heap )
            return Common::MakeFormattedError<Out>( "{}", heap.GetError() );
        GraphHeaps& graph = m_Slots[m_Slot].Graphs[m_Current];
        // Two transients sharing these bytes in one frame are two images: a cached one is reused only if no
        // other resource of this frame took it.
        for ( PlacedTexture& placed : graph.Textures )
        {
            if ( !placed.UsedThisFrame && placed.Heap == allocation.Heap && placed.Offset == allocation.Offset &&
                 placed.Resource->Matches( desc, accessMask ) )
            {
                placed.UsedThisFrame = true;
                return Common::MakeSuccess( Out( placed.Resource ) );
            }
        }
        const Common::ResultStr<std::shared_ptr<VulkanRdgTexture>> created = VulkanRdgTexture::CreatePlaced(
             m_Device, desc, accessMask, heap.GetValue()->Memory, allocation.Offset, name );
        if ( !created )
            return Common::MakeFormattedError<Out>( "{}", created.GetError() );
        graph.Textures.push_back(
             PlacedTexture{ allocation.Heap, allocation.Offset, accessMask, desc, created.GetValue(), true } );
        return Common::MakeSuccess( Out( created.GetValue() ) );
    }

    Common::ResultStr<std::shared_ptr<RDG::IPhysicalBuffer>>
    VulkanRdgTransientAllocator::PlaceBuffer( const RDG::Allocation& allocation, const RDG::BufferDesc& desc,
                                              uint32_t accessMask, std::string_view name )
    {
        using Out                                 = std::shared_ptr<RDG::IPhysicalBuffer>;
        const Common::ResultStr<const Heap*> heap = OpenHeap( allocation, RDG::MemoryClass::Buffer, name );
        if ( !heap )
            return Common::MakeFormattedError<Out>( "{}", heap.GetError() );
        GraphHeaps& graph = m_Slots[m_Slot].Graphs[m_Current];
        for ( PlacedBuffer& placed : graph.Buffers )
        {
            if ( !placed.UsedThisFrame && placed.Heap == allocation.Heap && placed.Offset == allocation.Offset &&
                 placed.AccessMask == accessMask && placed.Desc.Bytes == desc.Bytes )
            {
                placed.UsedThisFrame = true;
                return Common::MakeSuccess( Out( placed.Resource ) );
            }
        }
        const Common::ResultStr<std::shared_ptr<VulkanRdgBuffer>> created = VulkanRdgBuffer::CreatePlaced(
             m_Device, desc, accessMask, heap.GetValue()->Memory, allocation.Offset, name );
        if ( !created )
            return Common::MakeFormattedError<Out>( "{}", created.GetError() );
        graph.Buffers.push_back(
             PlacedBuffer{ allocation.Heap, allocation.Offset, accessMask, desc, created.GetValue(), true } );
        return Common::MakeSuccess( Out( created.GetValue() ) );
    }

    void VulkanRdgTransientAllocator::EndGraph( std::string_view )
    {
        // Placed resources stay cached for this slot's next frame; only the open-graph mark ends.
        m_Current = -1;
    }

    RDG::TransientAllocatorStats VulkanRdgTransientAllocator::GetStats() const
    {
        RDG::TransientAllocatorStats stats;
        // A replaced heap is reserved until its slot frees it.
        for ( const Slot& slot : m_Slots )
        {
            for ( const Heap& retired : slot.RetiredHeaps )
            {
                stats.ReservedBytes += retired.Desc.Bytes;
                ++stats.HeapCount;
            }
        }
        for ( const SharedHeap& shared : m_Shared )
        {
            if ( shared.Held.Memory == nullptr )
                continue;
            stats.ReservedBytes += shared.Held.Desc.Bytes;
            ++stats.HeapCount;
        }
        for ( const GraphHeaps& graph : m_Slots[m_Slot].Graphs )
        {
            stats.PlacedResources += static_cast<uint32_t>(
                 std::count_if( graph.Textures.begin(), graph.Textures.end(),
                                []( const PlacedTexture& placed ) { return placed.UsedThisFrame; } ) );
            stats.PlacedResources += static_cast<uint32_t>(
                 std::count_if( graph.Buffers.begin(), graph.Buffers.end(),
                                []( const PlacedBuffer& placed ) { return placed.UsedThisFrame; } ) );
        }
        return stats;
    }

    Common::BoolResultStr CheckAsyncPieceJoined( const RDG::CompileResult& result, const RDG::PipeSegment& piece,
                                                 std::string_view graph )
    {
        const std::vector<RDG::PipeSegment>& segments = result.Segments;
        size_t                               at       = segments.size();
        for ( size_t i = 0; i < segments.size(); ++i )
            if ( segments[i].OnPipe == piece.OnPipe && segments[i].FirstPosition == piece.FirstPosition &&
                 segments[i].LastPosition == piece.LastPosition )
                at = i;
        if ( at == segments.size() )
            return Common::MakeFormattedError( "graph '{}': the async segment of positions {}..{} is not one of "
                                               "its compiled segments",
                                               graph, piece.FirstPosition, piece.LastPosition );
        for ( size_t i = at + 1; i < segments.size(); ++i )
            if ( segments[i].OnPipe == RDG::Pipe::AsyncCompute )
                return Common::MakeSuccess( true ); // the later piece's join orders this one too
        for ( const uint32_t sync : piece.SignalSyncs )
        {
            if ( sync >= result.Syncs.size() )
                continue;
            const RDG::CrossPipeSync& join = result.Syncs[sync];
            if ( join.IsFork || join.WaitPipe != RDG::Pipe::Graphics )
                continue;
            if ( join.WaitPosition == RDG::CrossPipeSync::kJoinAtGraphEnd )
                return Common::MakeSuccess( true );
            for ( size_t i = at + 1; i < segments.size(); ++i )
                if ( segments[i].OnPipe == RDG::Pipe::Graphics &&
                     std::find( segments[i].WaitSyncs.begin(), segments[i].WaitSyncs.end(), sync ) !=
                          segments[i].WaitSyncs.end() )
                    return Common::MakeSuccess( true );
        }
        return Common::MakeFormattedError( "graph '{}': its last async segment (positions {}..{}) signals no join "
                                           "the graphics queue waits later in the graph, so the next graph's "
                                           "transient-set barrier would not follow its work",
                                           graph, piece.FirstPosition, piece.LastPosition );
    }
} // namespace Desert::Graphic::API::Vulkan
