#include "AllocationCounter.hpp"
#include "HostMemoryTag.hpp"

#include <Common/Core/DevInstruments.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <new>

#if defined( _WIN32 )
#include <malloc.h>
#elif defined( __APPLE__ )
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

namespace Common::Memory
{
    namespace
    {
        // A host census row in a slot. In a thread's own slot: the change not yet added to the process total,
        // written by the owner only (Peak unused). In the shared overflow slot: the process total itself, every
        // thread's flushed changes and the overflow threads' own, and its high-water mark in Peak.
        struct HostRow
        {
            std::atomic<int64_t> Bytes{ 0 };
            std::atomic<int64_t> Count{ 0 };
            std::atomic<int64_t> Peak{ 0 };
        };

        // One cache line set per thread: the owner is the only writer, so it adds with a load + store (no locked
        // read-modify-write); the reader (the profiler, the census) loads. Constant-initialised, so usable before
        // any static constructor runs - operator new is called before main.
        struct alignas( 64 ) Slot
        {
            std::atomic<uint64_t>                        Allocations{ 0 };
            std::atomic<uint64_t>                        Bytes{ 0 };
            std::atomic<uint64_t>                        Frees{ 0 };
            std::array<HostRow, kHostMemoryTagCount>     Host{};
        };

        // THE HOST CENSUS TOTALS (HostMemoryTag.hpp) are the overflow slot's host rows. A thread keeps its per-tag
        // change in its own slot and adds it there once it reaches kHostFlushBytes either way, so the shared lines
        // are written once per 64 KiB of a thread's churn, not once per allocation; the peak is raised at those
        // adds. A reader sums the totals and every slot's pending part, so a live figure is exact up to the adds
        // in flight; a peak can miss at most kHostFlushBytes per thread that was allocating at the peak.
        constexpr int64_t kHostFlushBytes = 64 * 1024;
        // The census is a development instrument: in Shipping no block is tagged, sized or footed, and operator
        // new / delete cost what they cost before it (one malloc / free and the three counters).
        constexpr bool kHostCensus = DESERT_DEV_INSTRUMENTS != 0;

        constexpr uint32_t    kSlots = 1024; // threads that ever allocated; later ones share the overflow slot
        Slot                  g_Slots[kSlots];
        Slot                  g_Overflow; // shared: fetch_add
        std::atomic<uint32_t> g_SlotsClaimed{ 0 };
        // Trivially constructed and destroyed: valid on a thread's first allocation and after its TLS teardown.
        thread_local Slot* t_Slot = nullptr;

        Slot& LocalSlot() noexcept
        {
            Slot* slot = t_Slot;
            if ( slot != nullptr )
                return *slot;
            const uint32_t index = g_SlotsClaimed.fetch_add( 1u, std::memory_order_relaxed );
            slot                 = &g_Overflow;
            if ( index < kSlots )
                slot = &g_Slots[index];
            t_Slot = slot;
            return *slot;
        }

        void Bump( std::atomic<uint64_t>& counter, const bool shared, const uint64_t amount ) noexcept
        {
            if ( shared )
            {
                counter.fetch_add( amount, std::memory_order_relaxed );
                return;
            }
            counter.store( counter.load( std::memory_order_relaxed ) + amount, std::memory_order_relaxed );
        }

        void ChargeHost( Slot& slot, const bool shared, const HostMemoryTag tag, int64_t bytes,
                         int64_t count ) noexcept
        {
            const auto index = static_cast<std::size_t>( tag );
            if ( !shared )
            {
                HostRow&      pending      = slot.Host[index];
                const int64_t pendingBytes = pending.Bytes.load( std::memory_order_relaxed ) + bytes;
                const int64_t pendingCount = pending.Count.load( std::memory_order_relaxed ) + count;
                if ( pendingBytes < kHostFlushBytes && pendingBytes > -kHostFlushBytes )
                {
                    pending.Bytes.store( pendingBytes, std::memory_order_relaxed );
                    pending.Count.store( pendingCount, std::memory_order_relaxed );
                    return;
                }
                bytes = pendingBytes;
                count = pendingCount;
            }
            HostRow& total = g_Overflow.Host[index];
            total.Count.fetch_add( count, std::memory_order_relaxed );
            const int64_t live = total.Bytes.fetch_add( bytes, std::memory_order_relaxed ) + bytes;
            int64_t       peak = total.Peak.load( std::memory_order_relaxed );
            while ( live > peak && !total.Peak.compare_exchange_weak( peak, live, std::memory_order_relaxed ) )
            {
            }
            if ( !shared )
            {
                // After the add: a census read between the two lines counts this part twice, never drops it.
                slot.Host[index].Bytes.store( 0, std::memory_order_relaxed );
                slot.Host[index].Count.store( 0, std::memory_order_relaxed );
            }
        }

        // THE TAG TRAVELS WITH THE BLOCK, IN A 16-B FOOTER AT THE END OF ITS USABLE SIZE, only when a scope is
        // open on the allocating thread. At the end and not in front: the pointer handed out stays the pointer
        // malloc returned. Outside Shipping spdlog, ImGui, Jolt, Luau and Optick are DLLs whose operator delete is
        // the C runtime's, so a block can cross modules both ways (an exported spdlog class made here by
        // std::make_unique is deleted by its deleting destructor, compiled there): with a header in front, either
        // direction frees a pointer malloc never returned. With the footer both stay valid free() calls, and only
        // the census misses such a block. The footer is found from the allocator's own usable size of the block,
        // read inside the block, so no byte outside an allocation is ever read. An untagged block has its footer
        // word zeroed at allocation and a freed footer is zeroed, so only a live tagged block carries a cookie;
        // the cookie mixes the block's address with its size and tag, so user bytes matching one are a 2^-64
        // accident.
        struct Footer
        {
            uint64_t Cookie      = 0; // FooterCookie( block, BytesAndTag ); 0 = no footer
            uint64_t BytesAndTag = 0; // bytes asked for << 8 | tag
        };
        constexpr std::size_t kFooterBytes = sizeof( Footer );
        static_assert( kFooterBytes == 16, "the footer is the 16 B the design costs per tagged block" );

        uint64_t FooterCookie( const void* const block, const uint64_t bytesAndTag ) noexcept
        {
            uint64_t mixed = static_cast<uint64_t>( reinterpret_cast<uintptr_t>( block ) ) ^
                             0x9E3779B97F4A7C15ull ^ ( bytesAndTag * 0xBF58476D1CE4E5B9ull );
            mixed ^= mixed >> 31;
            mixed *= 0x94D049BB133111EBull;
            mixed ^= mixed >> 29;
            return mixed | 1u; // never 0: 0 is the cleared word
        }

        // What the allocator holds for the block: the place of the footer, and an untagged block's charge (the
        // bytes an untagged block asked for are kept nowhere, so its row counts what the allocator gave it).
        std::size_t UsableSize( void* const memory, const std::size_t alignment ) noexcept
        {
#if defined( _WIN32 )
            if ( alignment != 0 )
                return ::_aligned_msize( memory, alignment, 0 );
            return ::_msize( memory );
#elif defined( __APPLE__ )
            (void)alignment;
            return ::malloc_size( memory );
#else
            (void)alignment;
            return ::malloc_usable_size( memory );
#endif
        }

        char* FooterAt( void* const memory, const std::size_t usable ) noexcept
        {
            return static_cast<char*>( memory ) + ( usable - kFooterBytes );
        }

        void* RawAllocate( const std::size_t bytes, const std::size_t alignment ) noexcept
        {
            if ( alignment == 0 )
                return std::malloc( bytes );
#if defined( _WIN32 )
            return ::_aligned_malloc( bytes, alignment );
#else
            void* memory = nullptr;
            if ( ::posix_memalign( &memory, alignment, bytes ) != 0 )
                return nullptr;
            return memory;
#endif
        }

        void RawFree( void* const memory, const std::size_t alignment ) noexcept
        {
#if defined( _WIN32 )
            if ( alignment != 0 )
            {
                ::_aligned_free( memory );
                return;
            }
#else
            (void)alignment;
#endif
            std::free( memory );
        }

        // Charges the host census for a new block; a tagged block's footer is written here.
        void FootAndCharge( Slot& slot, const bool shared, void* const memory, const std::size_t bytes,
                            const std::size_t alignment, const HostMemoryTag tag ) noexcept
        {
            const std::size_t usable = UsableSize( memory, alignment );
            if ( tag != HostMemoryTag::Untagged )
            {
                Footer footer;
                footer.BytesAndTag = ( static_cast<uint64_t>( bytes ) << 8 ) | static_cast<uint64_t>( tag );
                footer.Cookie      = FooterCookie( memory, footer.BytesAndTag );
                std::memcpy( FooterAt( memory, usable ), &footer, kFooterBytes );
                ChargeHost( slot, shared, tag, static_cast<int64_t>( bytes ), 1 );
                return;
            }
            if ( usable >= kFooterBytes )
            {
                constexpr uint64_t cleared = 0;
                std::memcpy( FooterAt( memory, usable ), &cleared, sizeof( cleared ) );
            }
            ChargeHost( slot, shared, HostMemoryTag::Untagged, static_cast<int64_t>( usable ), 1 );
        }

        // Counts the allocation and, outside Shipping, charges the host census.
        void* Account( void* const memory, const std::size_t bytes, const std::size_t alignment,
                       const HostMemoryTag tag ) noexcept
        {
            Slot&      slot   = LocalSlot();
            const bool shared = &slot == &g_Overflow;
            Bump( slot.Allocations, shared, 1u );
            Bump( slot.Bytes, shared, static_cast<uint64_t>( bytes ) );
            if constexpr ( kHostCensus )
                FootAndCharge( slot, shared, memory, bytes, alignment, tag );
            return memory;
        }

        // The tag in force for a new block and the bytes to ask the allocator for (a tagged block's footer on
        // top). False when the request does not fit the footer's size field.
        bool Request( std::size_t& bytes, std::size_t& request, HostMemoryTag& tag ) noexcept
        {
            if ( bytes == 0 )
                bytes = 1; // a distinct non-null pointer for a zero-size request
            tag = kHostCensus ? CurrentHostMemoryTag() : HostMemoryTag::Untagged;
            if ( static_cast<std::size_t>( tag ) >= kHostMemoryTagCount )
                tag = HostMemoryTag::Untagged; // HostMemoryTag::Count is a size, not a row
            request = bytes;
            if ( tag == HostMemoryTag::Untagged )
                return true;
            if ( bytes > ( std::numeric_limits<std::size_t>::max() >> 8 ) - kFooterBytes )
                return false;
            request = bytes + kFooterBytes;
            return true;
        }

        // The throwing forms: the standard's new_handler loop; with no handler the process ends here (this engine
        // has no exception path for out-of-memory).
        void* AllocateOrEnd( std::size_t bytes, const std::size_t alignment ) noexcept
        {
            std::size_t   request = 0;
            HostMemoryTag tag     = HostMemoryTag::Untagged;
            if ( !Request( bytes, request, tag ) )
                std::terminate();
            for ( ;; )
            {
                if ( void* const memory = RawAllocate( request, alignment ); memory != nullptr )
                    return Account( memory, bytes, alignment, tag );
                const std::new_handler handler = std::get_new_handler();
                if ( handler == nullptr )
                    std::terminate();
                handler();
            }
        }

        void* AllocateOrNull( std::size_t bytes, const std::size_t alignment ) noexcept
        {
            std::size_t   request = 0;
            HostMemoryTag tag     = HostMemoryTag::Untagged;
            if ( !Request( bytes, request, tag ) )
                return nullptr;
            void* const memory = RawAllocate( request, alignment );
            if ( memory == nullptr )
                return nullptr;
            return Account( memory, bytes, alignment, tag );
        }

        // Debits the row the block was charged to: its footer's tag, or Untagged by its usable size.
        void DebitHost( Slot& slot, const bool shared, void* const memory, const std::size_t alignment ) noexcept
        {
            const std::size_t usable = UsableSize( memory, alignment );
            HostMemoryTag     tag    = HostMemoryTag::Untagged;
            int64_t           debit  = static_cast<int64_t>( usable );
            if ( usable > kFooterBytes )
            {
                Footer      footer;
                char* const at = FooterAt( memory, usable );
                std::memcpy( &footer, at, kFooterBytes );
                const uint64_t row   = footer.BytesAndTag & 0xFFu;
                const uint64_t asked = footer.BytesAndTag >> 8;
                if ( footer.Cookie == FooterCookie( memory, footer.BytesAndTag ) && row != 0 &&
                     row < kHostMemoryTagCount && asked + kFooterBytes <= usable )
                {
                    tag                        = static_cast<HostMemoryTag>( row );
                    debit                      = static_cast<int64_t>( asked );
                    constexpr uint64_t cleared = 0;
                    std::memcpy( at, &cleared, sizeof( cleared ) ); // a later block here must not read as tagged
                }
            }
            ChargeHost( slot, shared, tag, -debit, -1 );
        }

        // Counts the free and, outside Shipping, debits the host census; then frees the block.
        void Free( void* const memory, const std::size_t alignment ) noexcept
        {
            if ( memory == nullptr )
                return;
            Slot&      slot   = LocalSlot();
            const bool shared = &slot == &g_Overflow;
            if constexpr ( kHostCensus )
                DebitHost( slot, shared, memory, alignment );
            Bump( slot.Frees, shared, 1u );
            RawFree( memory, alignment );
        }
    } // namespace

    AllocationCounts ReadAllocationCounts() noexcept
    {
        AllocationCounts total;
        uint32_t         claimed = g_SlotsClaimed.load( std::memory_order_relaxed );
        if ( claimed > kSlots )
            claimed = kSlots;
        const auto add = [&total]( const Slot& slot )
        {
            total.Allocations += slot.Allocations.load( std::memory_order_relaxed );
            total.Bytes += slot.Bytes.load( std::memory_order_relaxed );
            total.Frees += slot.Frees.load( std::memory_order_relaxed );
        };
        for ( uint32_t index = 0; index < claimed; ++index )
            add( g_Slots[index] );
        add( g_Overflow );
        return total;
    }

    // HostMemoryTag.hpp. Implemented beside the slots it sums (the replacement below is their only writer). A
    // row reads below zero only when blocks the C runtime of another module allocated are freed here (charged
    // nowhere, debited from Untagged); the census then prints 0 for it.
    HostMemorySnapshot ReadHostMemory() noexcept
    {
        std::array<int64_t, kHostMemoryTagCount> bytes{};
        std::array<int64_t, kHostMemoryTagCount> counts{};
        for ( std::size_t row = 0; row < kHostMemoryTagCount; ++row )
        {
            bytes[row]  = g_Overflow.Host[row].Bytes.load( std::memory_order_relaxed );
            counts[row] = g_Overflow.Host[row].Count.load( std::memory_order_relaxed );
        }
        uint32_t claimed = g_SlotsClaimed.load( std::memory_order_relaxed );
        if ( claimed > kSlots )
            claimed = kSlots;
        for ( uint32_t index = 0; index < claimed; ++index )
            for ( std::size_t row = 0; row < kHostMemoryTagCount; ++row )
            {
                bytes[row] += g_Slots[index].Host[row].Bytes.load( std::memory_order_relaxed );
                counts[row] += g_Slots[index].Host[row].Count.load( std::memory_order_relaxed );
            }
        HostMemorySnapshot snapshot;
        for ( std::size_t row = 0; row < kHostMemoryTagCount; ++row )
        {
            HostMemoryRow& out = snapshot.Rows[row];
            out.LiveBytes      = bytes[row] > 0 ? static_cast<uint64_t>( bytes[row] ) : 0u;
            out.LiveCount      = counts[row] > 0 ? static_cast<uint64_t>( counts[row] ) : 0u;
            const int64_t peak = g_Overflow.Host[row].Peak.load( std::memory_order_relaxed );
            out.PeakBytes      = peak > 0 ? static_cast<uint64_t>( peak ) : 0u;
            if ( out.PeakBytes < out.LiveBytes )
                out.PeakBytes = out.LiveBytes; // the slots' pending parts, not yet added to the total
            snapshot.TaggedLiveBytes += out.LiveBytes;
        }
        return snapshot;
    }
} // namespace Common::Memory

// THE PROCESS' REPLACEMENT GLOBAL OPERATORS. They allocate where the defaults did (malloc - mimalloc through its
// redirect in Release/Shipping on Windows; _aligned_malloc / posix_memalign for the aligned forms), count, and
// charge the host census.
namespace
{
    std::size_t AlignOf( const std::align_val_t alignment ) noexcept
    {
        return static_cast<std::size_t>( alignment );
    }
} // namespace

void* operator new( std::size_t bytes )
{
    return Common::Memory::AllocateOrEnd( bytes, 0 );
}
void* operator new[]( std::size_t bytes )
{
    return Common::Memory::AllocateOrEnd( bytes, 0 );
}
void* operator new( std::size_t bytes, const std::nothrow_t& ) noexcept
{
    return Common::Memory::AllocateOrNull( bytes, 0 );
}
void* operator new[]( std::size_t bytes, const std::nothrow_t& ) noexcept
{
    return Common::Memory::AllocateOrNull( bytes, 0 );
}
void* operator new( std::size_t bytes, std::align_val_t alignment )
{
    return Common::Memory::AllocateOrEnd( bytes, AlignOf( alignment ) );
}
void* operator new[]( std::size_t bytes, std::align_val_t alignment )
{
    return Common::Memory::AllocateOrEnd( bytes, AlignOf( alignment ) );
}
void* operator new( std::size_t bytes, std::align_val_t alignment, const std::nothrow_t& ) noexcept
{
    return Common::Memory::AllocateOrNull( bytes, AlignOf( alignment ) );
}
void* operator new[]( std::size_t bytes, std::align_val_t alignment, const std::nothrow_t& ) noexcept
{
    return Common::Memory::AllocateOrNull( bytes, AlignOf( alignment ) );
}

void operator delete( void* memory ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete[]( void* memory ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete( void* memory, std::size_t ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete[]( void* memory, std::size_t ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete( void* memory, const std::nothrow_t& ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete[]( void* memory, const std::nothrow_t& ) noexcept
{
    Common::Memory::Free( memory, 0 );
}
void operator delete( void* memory, std::align_val_t alignment ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
void operator delete[]( void* memory, std::align_val_t alignment ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
void operator delete( void* memory, std::size_t, std::align_val_t alignment ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
void operator delete[]( void* memory, std::size_t, std::align_val_t alignment ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
void operator delete( void* memory, std::align_val_t alignment, const std::nothrow_t& ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
void operator delete[]( void* memory, std::align_val_t alignment, const std::nothrow_t& ) noexcept
{
    Common::Memory::Free( memory, AlignOf( alignment ) );
}
