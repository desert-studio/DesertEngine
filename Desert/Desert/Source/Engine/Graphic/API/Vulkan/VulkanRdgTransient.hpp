#pragma once

#include <Engine/Graphic/API/Vulkan/VulkanRenderGraph.hpp>
#include <Engine/Graphic/GpuMemoryBudget.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The render graph's transient memory on Vulkan (RDG-ALIAS A1): ONE set of heaps that the aliasing plan of every
// graph places images and buffers into (UE: FRDGTransientResourceAllocator over FRHITransientHeapCache).
namespace Desert::Graphic::API::Vulkan
{
    // RDG-CONTRACTS A(1). The Vulkan ITransientAllocator; REPLACES VulkanRdgPool for every non-extracted
    // transient (the pool survives only for extracted transients, which need a dedicated allocation).
    // Responsibility: one VkDeviceMemory block per heap of THE SET (vmaAllocateMemory with MemoryTypeBits = the
    // heap's intersection, size = Bytes, alignment = Alignment), and images / buffers created with the same create
    // info VulkanRdgMemoryRequirements measured (so the plan's size is the size bound) and bound with
    // vmaBindImageMemory2 / vmaBindBufferMemory2 at the allocation's offset. Placed resources are cached per
    // (slot, graph, heap, offset, desc, usage) so an unchanged plan reuses its VkImage objects; a changed plan
    // destroys the stale ones at the slot's next BeginFrameSlot.
    // THE SET (MEM-BUDGET2 D8, UE FRHITransientHeapCache: graphs take their heaps from one cache and hold the
    // bytes only while they execute). Every graph of every frame slot, async-compute segments or not, maps its
    // plan's heap i onto the set's heap keyed (class, memory types, ordinal of that key in the plan), sized for
    // the largest graph wanting it: the graphs hold the same bytes in turn, so the transient memory is one frame's
    // worth, not one per slot. Heaps are named "RDG heap <class>" (MemoryWindow.hpp: the RdgHeaps row).
    // THE ORDERING PROOF. One memory barrier (ALL_COMMANDS -> ALL_COMMANDS, writes -> reads and writes) recorded
    // in a graph's first graphics piece orders it after every earlier holder of the bytes, this frame's or a frame
    // still in flight: (1) a graph's first piece is on the graphics queue - an async run forks from a graphics
    // producer of the same graph, or from the graphics prologue segment (RDGCompile.cpp:1700-1712, the backend
    // refuses a graph whose first piece is async); every async piece waits on such a fork, or follows on the
    // compute queue a piece that waits on one (the backend refuses an unforked piece, BeginPipeSegment), so it is
    // ordered after the barrier by the fork's semaphore; (2) every graph ends with both pipes idle relative to the
    // graphics queue - each async piece's work is joined before the graph's last graphics submission
    // (RDGCompileResult.hpp:170, checked as an error value at VulkanRdgBackend::EndPipeSegment); the graphics
    // queue executes in submission order, so a later graph's barrier comes after all of an earlier graph's work.
    // THE SET'S LIFE (D9). A heap that has to grow is replaced: the old one, and every slot's resources placed in
    // it, are freed at the current slot's next BeginFrameSlot (every frame that used them is then complete).
    // Idle frames (no graph recorded) keep the set as it is. A heap leaves the set, or is traded for one of the
    // plan's size, only when the largest want of its key stayed at most half of it (zero: no plan asked for the
    // key) for kGarbageCollectLatency frames in which a graph WAS recorded - or for kPressureLatency frames while
    // the GpuMemoryBudget grants less than the set needs (idle frames counted too), and kPressureLatency
    // recorded frames while only another client waits for memory.
    // THE BUDGET (RT-WIN-PROOF-MEM): the set is ONE GpuMemoryBudget client; minimum = desired = the bytes one
    // frame's plans want of the set (the largest over the last kPlacedFrames recorded frames), held = allocated.
    // Who calls it: VulkanRdgBackend::BeginGraph / EndGraph / AbandonGraph, and the renderer's frame loop
    // (BeginFrameSlot, right after the frames-in-flight fence wait - where VulkanRdgPool::BeginFrame is called
    // today). Never: free or rebind memory a submitted, unwaited frame may use; bind two live resources of the
    // same graph to intersecting bytes unless the plan's lifetimes are disjoint.
    class VulkanRdgTransientAllocator final : public RDG::ITransientAllocator
    {
    public:
        VulkanRdgTransientAllocator( const VulkanRdgDevice& device, uint32_t frameSlots );
        ~VulkanRdgTransientAllocator() override;
        VulkanRdgTransientAllocator( const VulkanRdgTransientAllocator& )            = delete;
        VulkanRdgTransientAllocator& operator=( const VulkanRdgTransientAllocator& ) = delete;

        void                                                      BeginFrameSlot( uint32_t slot ) override;
        // The interface cannot tell its caller to record the reuse barrier: it is refused once an earlier graph
        // used the set (the Vulkan backend reserves through ReserveGraphHeaps).
        Common::BoolResultStr                                     ReserveHeaps( std::string_view                        graph,
                                                                                std::span<const RDG::TransientHeapDesc> heaps ) override;
        // Maps the graph's plan onto the set (see THE SET), growing the heaps it needs.
        // Returns true when the caller must record, in the graph's first graphics piece and before its first
        // access, a full memory barrier (ALL_COMMANDS -> ALL_COMMANDS, writes -> reads and writes): an earlier
        // graph used the bytes (see THE ORDERING PROOF).
        Common::ResultStr<bool>                                   ReserveGraphHeaps( std::string_view                        graph,
                                                                                     std::span<const RDG::TransientHeapDesc> heaps );
        Common::ResultStr<std::shared_ptr<RDG::IPhysicalTexture>> PlaceTexture( const RDG::Allocation&  allocation,
                                                                                const RDG::TextureDesc& desc,
                                                                                uint32_t                accessMask,
                                                                                std::string_view name ) override;
        Common::ResultStr<std::shared_ptr<RDG::IPhysicalBuffer>>  PlaceBuffer( const RDG::Allocation& allocation,
                                                                               const RDG::BufferDesc& desc,
                                                                               uint32_t               accessMask,
                                                                               std::string_view name ) override;
        void                                                      EndGraph( std::string_view graph ) override;
        [[nodiscard]] RDG::TransientAllocatorStats                GetStats() const override;

    private:
        struct Heap
        {
            RDG::TransientHeapDesc Desc; // what was allocated (Bytes / Alignment may exceed the plan's)
            VmaAllocation          Memory     = nullptr;
            uint32_t               MemoryType = 0;
            // The heap's ledger row (TransientHeap, owner Device): opened with the memory, closed when it is
            // freed - a replaced heap carries its row into the slot's RetiredHeaps until the slot frees it.
            ResourceOwnership Ledger;
        };
        // UE RHI transient allocator's GarbageCollectLatency (16 there): recorded frames a heap of the set may
        // stay at least twice the largest want of its key (or unwanted) before its bytes go back to the driver.
        static constexpr uint32_t kGarbageCollectLatency = 8;
        // The same while the budget grants less than the set needs or another client waits for memory.
        static constexpr uint32_t kPressureLatency = 1;
        // Recorded frames whose largest want is the client's minimum: one frame without a view does not give its
        // bytes away.
        static constexpr uint32_t kPlacedFrames = 8;
        // One heap of the set. Memory == nullptr: emptied (shrunk or unwanted), the index stays so the graphs'
        // SharedIndex stay valid.
        struct SharedHeap
        {
            RDG::MemoryClass Class          = RDG::MemoryClass::Texture;
            uint32_t         MemoryTypeBits = 0;
            uint32_t         Ordinal        = 0;
            Heap             Held;
            uint64_t         WantThisFrame   = 0; // the largest Bytes a graph of this frame asked for
            uint32_t         OversizedFrames = 0; // counted frames the largest want was at most half of it
        };
        struct PlacedTexture
        {
            uint32_t                          Heap       = 0;
            uint64_t                          Offset     = 0;
            uint32_t                          AccessMask = 0;
            RDG::TextureDesc                  Desc;
            std::shared_ptr<VulkanRdgTexture> Resource;
            bool                              UsedThisFrame = false;
        };
        struct PlacedBuffer
        {
            uint32_t                         Heap       = 0;
            uint64_t                         Offset     = 0;
            uint32_t                         AccessMask = 0;
            RDG::BufferDesc                  Desc;
            std::shared_ptr<VulkanRdgBuffer> Resource;
            bool                             UsedThisFrame = false;
        };
        // One graph's resources placed in the set, in one slot. A graph name recorded twice in one frame gets a
        // second entry: its resources must not be the first recording's (the second's acquire barriers cannot see
        // the first's accesses).
        struct GraphHeaps
        {
            std::string                Graph;
            bool                       UsedThisFrame = false;
            std::vector<uint32_t>      SharedIndex; // the plan's heap i -> m_Shared[SharedIndex[i]]
            std::vector<PlacedTexture> Textures;
            std::vector<PlacedBuffer>  Buffers;
        };
        struct Slot
        {
            std::vector<GraphHeaps> Graphs;
            bool                    Recorded = false; // a graph reserved in the slot's frame
            // Heaps of the set this slot's frame replaced (grown or shrunk): freed at its next BeginFrameSlot,
            // after the resources placed in them (every frame that used them has then completed).
            std::vector<Heap> RetiredHeaps;
            // Resources of changed plans or replaced heaps, destroyed at this slot's next BeginFrameSlot.
            std::vector<std::shared_ptr<VulkanRdgTexture>> RetiredTextures;
            std::vector<std::shared_ptr<VulkanRdgBuffer>>  RetiredBuffers;
        };

        // Retires every slot's resources placed in the set's heap @p index, and its bytes, into the current slot.
        void        RetireShared( uint32_t index );
        static void RetirePlaced( Slot& slot, GraphHeaps& graph, uint32_t heap );
        static void Release( Slot& slot, GraphHeaps& graph );
        // Declares to the budget what the recorded frames want of the set and what is held; sets m_Latency.
        void        DeclareToBudget();
        // Maps the plan's heaps onto the set, growing it.
        [[nodiscard]] Common::BoolResultStr ReserveShared( GraphHeaps&                             entry,
                                                           std::span<const RDG::TransientHeapDesc> heaps );
        // Fills @p out (a heap is move-only: it holds its ledger row), named "RDG heap <class>".
        [[nodiscard]] Common::BoolResultStr AllocateHeap( const RDG::TransientHeapDesc& desc, Heap& out ) const;
        [[nodiscard]] Common::ResultStr<const Heap*>
        OpenHeap( const RDG::Allocation& allocation, RDG::MemoryClass memoryClass, std::string_view name ) const;

        const VulkanRdgDevice& m_Device;
        std::vector<Slot>      m_Slots;
        uint32_t               m_Slot  = 0;
        bool                   m_Begun = false; // BeginFrameSlot was called at least once
        // THE SET: the heaps of every graph of every frame slot.
        std::vector<SharedHeap>             m_Shared;
        GpuMemoryBudget::Client             m_Budget{ "RDG transient heaps", 1.0f };
        std::array<uint64_t, kPlacedFrames> m_PlacedBytes{}; // a ring of the last recorded frames' wants
        uint32_t                            m_PlacedFrame = 0;
        // How long unwanted bytes are kept: kPressureLatency or kGarbageCollectLatency.
        uint32_t m_Latency    = kGarbageCollectLatency;
        bool     m_GrantBelow = false; // the budget grants less than the set needs: idle frames count too
        bool     m_SharedUsed = false; // a graph held the set: the next one needs the barrier
        bool     m_Recorded   = false; // a graph reserved since the last BeginFrameSlot
        int32_t  m_Current    = -1;    // the open graph's index in the slot's Graphs, -1 between graphs
    };

    // THE TRANSIENT SET'S INVARIANT (MEM-BUDGET2 D8; THE ORDERING PROOF above, its (2)): the work of
    // every async piece is complete before the graph's last graphics submission, so the next graph's reuse
    // barrier on the graphics queue follows it (RDGCompileResult.hpp:170). A piece is covered by a later async
    // piece of the same graph (one queue; a semaphore signal waits for everything submitted before it on its
    // queue), or, the last piece, by a join of its own that the graphics queue waits later in this graph: a
    // pass of a later graphics segment, or the graph's tail (kJoinAtGraphEnd).
    // Called by VulkanRdgBackend::EndPipeSegment for every async segment of the graph @p graph.
    [[nodiscard]] Common::BoolResultStr CheckAsyncPieceJoined( const RDG::CompileResult& result,
                                                               const RDG::PipeSegment&   piece,
                                                               std::string_view          graph );
} // namespace Desert::Graphic::API::Vulkan
