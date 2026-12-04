#include "MemoryReadout.hpp"

#include <atomic>
#include <format>
#include <iterator>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Desert::Graphic
{
    namespace
    {
        /// Bytes as a human reads them, beside the exact figure. Both, always: MB is what a person
        /// compares across runs and the byte count is what a test pins, and a report that carried only
        /// the rounded one could not be asserted on.
        std::string Bytes( const uint64_t bytes )
        {
            const double mb = static_cast<double>( bytes ) / ( 1024.0 * 1024.0 );
            char         text[64];
            std::snprintf( text, sizeof( text ), "%llu B (%.1f MB)", static_cast<unsigned long long>( bytes ),
                           mb );
            return text;
        }

        // THE WATCH'S STATE: one object, owned by MemoryWatch and touched by nothing else.
        //
        // The per-frame counters are atomic rather than mutexed. Every one is written in BeginFrame and read by the
        // log, the HUD and the control channel, so the only hazard is a torn 64-bit read; relaxed atomics remove it
        // for the price of nothing. A mutex there would put a lock on the frame's first instruction to protect
        // independent counters that never have to agree with each other at an instant.
        //
        // The memory window is mutexed: its fields DO have to agree (a peak beside the frame count it covers, a
        // split beside the total it partitions), and it is touched a handful of times a frame at most.
        struct WatchState
        {
            std::atomic<uint64_t> Frames{ 0 };
            std::atomic<uint64_t> BaselineResident{ 0 };
            std::atomic<uint64_t> BaselineDeviceUsage{ 0 };
            std::atomic<uint64_t> PeakResident{ 0 };
            std::atomic<uint64_t> PeakDeviceUsage{ 0 };
            // Capacity in the high word, live in the low one, so a reader never sees one frame's live against
            // another frame's capacity. 0 = no table: a made table always has a non-zero capacity.
            std::atomic<uint64_t> LastBindless{ 0 };
            // GRASS-VRAM-BUDGET-1: the last sampled frame's device-local usage and budget (0: unknown).
            std::atomic<uint64_t> LastDeviceUsage{ 0 };
            std::atomic<uint64_t> LastDeviceBudget{ 0 };

            std::mutex   WindowMutex;
            bool         WindowIsOpen = false;
            MemoryWindow Window;     // the open window (meaningful while WindowIsOpen)
            MemoryWindow LastWindow; // the last window closed or discarded
            // LastWindow's largest Other names (ReadAllocatorLargest), or why they were not read; both empty
            // while LastWindow is not Closed.
            std::vector<AllocationNameBytes> LastWindowOther;
            std::string                      LastWindowOtherUnknown;
        };
        WatchState g_Watch;

        void RaisePeak( std::atomic<uint64_t>& peak, const uint64_t value )
        {
            uint64_t seen = peak.load( std::memory_order_relaxed );
            while ( value > seen && !peak.compare_exchange_weak( seen, value, std::memory_order_relaxed ) )
            {
            }
        }
    } // namespace

    std::string MemoryReadout::Report() const
    {
        std::string text;

        // 1. The device, as the driver sees it.
        if ( !Device.BudgetKnown )
        {
            text += "device=unknown (driver memory budget not reported)";
        }
        else
        {
            text += "device-local usage=" + Bytes( Device.DeviceLocalUsage() ) +
                    " of budget=" + Bytes( Device.DeviceLocalBudget() );
        }
        text += " over " + std::to_string( Device.Heaps.size() ) + " heap(s)";

        // 2. The ledger — the total AND its coverage, because a subtotal presented as a total is the
        // defect this whole type exists because of.
        text += "\n  ledger: " + Bytes( Ledger.Bytes ) + " over " + std::to_string( Ledger.BytesKnownFor ) +
                " of " + std::to_string( Ledger.Live ) + " live objects";
        if ( Ledger.Live > Ledger.BytesKnownFor )
        {
            text += " (" + std::to_string( Ledger.Live - Ledger.BytesKnownFor ) +
                    " report no size, so this total is a FLOOR)";
        }

        // 3. The process — every byte, and the one number that saw the world scene.
        text += "\n  " + Process.Describe();
        if ( Process.Known )
        {
            text += " = resident " + Bytes( Process.Resident ) + ", peak " + Bytes( Process.Peak );
        }

        // 4. The bindless texture table: one slot per uploaded texture, so live tracks the textures resident.
        if ( Bindless )
            std::format_to( std::back_inserter( text ), "\n  Bindless: {} live / {}", Bindless->Live,
                            Bindless->Capacity );

        return text;
    }

    void MemoryWatch::SampleFrame( const MemoryReadout& readout )
    {
        const uint64_t resident     = readout.Process.Known ? readout.Process.Resident : 0;
        const uint64_t deviceUsage  = readout.Device.BudgetKnown ? readout.Device.DeviceLocalUsage() : 0;
        const uint64_t deviceBudget = readout.Device.BudgetKnown ? readout.Device.DeviceLocalBudget() : 0;

        // The baseline is the FIRST sample, claimed exactly once. `fetch_add` returning the previous
        // value is what makes "am I the first frame" a single atomic question rather than a check
        // followed by a store that two threads could both pass.
        if ( g_Watch.Frames.fetch_add( 1, std::memory_order_relaxed ) == 0 )
        {
            g_Watch.BaselineResident.store( resident, std::memory_order_relaxed );
            g_Watch.BaselineDeviceUsage.store( deviceUsage, std::memory_order_relaxed );
        }

        RaisePeak( g_Watch.PeakResident, resident );
        RaisePeak( g_Watch.PeakDeviceUsage, deviceUsage );
        g_Watch.LastDeviceUsage.store( deviceUsage, std::memory_order_relaxed );
        g_Watch.LastDeviceBudget.store( deviceBudget, std::memory_order_relaxed );
        g_Watch.LastBindless.store(
             readout.Bindless ? ( uint64_t{ readout.Bindless->Capacity } << 32U ) | readout.Bindless->Live : 0,
             std::memory_order_relaxed );
    }

    std::optional<BindlessOccupancy> MemoryWatch::LastBindless()
    {
        const uint64_t packed = g_Watch.LastBindless.load( std::memory_order_relaxed );
        if ( packed == 0 )
            return std::nullopt;
        return BindlessOccupancy{ .Live     = static_cast<uint32_t>( packed & 0xFFFFFFFFU ),
                                  .Capacity = static_cast<uint32_t>( packed >> 32U ) };
    }

    uint64_t MemoryWatch::LastDeviceLocalUsage()
    {
        return g_Watch.LastDeviceUsage.load( std::memory_order_relaxed );
    }

    uint64_t MemoryWatch::LastDeviceLocalBudget()
    {
        return g_Watch.LastDeviceBudget.load( std::memory_order_relaxed );
    }

    bool MemoryWatch::OverBudget()
    {
        const uint64_t budget = g_Watch.LastDeviceBudget.load( std::memory_order_relaxed );
        return budget != 0 && g_Watch.LastDeviceUsage.load( std::memory_order_relaxed ) > budget;
    }

    uint64_t MemoryWatch::FramesSampled()
    {
        return g_Watch.Frames.load( std::memory_order_relaxed );
    }

    uint64_t MemoryWatch::PeakProcessResident()
    {
        return g_Watch.PeakResident.load( std::memory_order_relaxed );
    }

    uint64_t MemoryWatch::PeakDeviceLocalUsage()
    {
        return g_Watch.PeakDeviceUsage.load( std::memory_order_relaxed );
    }

    uint64_t MemoryWatch::BaselineProcessResident()
    {
        return g_Watch.BaselineResident.load( std::memory_order_relaxed );
    }

    uint64_t MemoryWatch::BaselineDeviceLocalUsage()
    {
        return g_Watch.BaselineDeviceUsage.load( std::memory_order_relaxed );
    }

    std::string MemoryWatch::Report()
    {
        const uint64_t frames = FramesSampled();
        if ( frames == 0 )
        {
            // NOT "0 MB of growth". The detector having never run and the process having never grown are
            // different facts, and a reader given the second when the first is true stops looking.
            return "watch: never sampled (no frame has begun yet)";
        }

        const uint64_t baseResident = BaselineProcessResident();
        const uint64_t peakResident = PeakProcessResident();
        const uint64_t baseDevice   = BaselineDeviceLocalUsage();
        const uint64_t peakDevice   = PeakDeviceLocalUsage();

        std::string text = "watch over " + std::to_string( frames ) + " frame(s):";
        if ( baseResident == 0 && peakResident == 0 )
        {
            // Same rule as the device line below: both zero means the platform never answered, and
            // "grew 0 B" would be read as a process that did not grow.
            text += "\n  process resident: unknown (the platform query never answered)";
        }
        else
        {
            text += "\n  process resident: baseline " + Bytes( baseResident ) + " -> peak " +
                    Bytes( peakResident ) + ", grew " + Bytes( peakResident - baseResident );
        }
        if ( peakDevice == 0 && baseDevice == 0 )
        {
            text += "\n  device-local usage: unknown (no budget extension, or nothing device-local)";
        }
        else
        {
            text += "\n  device-local usage: baseline " + Bytes( baseDevice ) + " -> peak " + Bytes( peakDevice ) +
                    ", grew " + Bytes( peakDevice - baseDevice );
        }
        return text;
    }

    void MemoryWatch::OpenWindow()
    {
        const std::lock_guard lock( g_Watch.WindowMutex );
        g_Watch.WindowIsOpen = true;
        g_Watch.Window       = MemoryWindow{};
    }

    bool MemoryWatch::WindowOpen()
    {
        const std::lock_guard lock( g_Watch.WindowMutex );
        return g_Watch.WindowIsOpen;
    }

    void MemoryWatch::SampleWindow( const uint64_t allocated, const uint64_t blocks, const uint64_t owed )
    {
        const std::lock_guard lock( g_Watch.WindowMutex );
        if ( g_Watch.WindowIsOpen )
            g_Watch.Window.Sample( allocated, blocks, owed );
    }

    void MemoryWatch::CloseWindow( const std::array<uint64_t, kMemoryOwnerCount>& owners )
    {
        if ( !WindowOpen() )
            return;
        // The walk outside the lock: milliseconds, and the frame sample must not wait on it. Nothing is recorded
        // between the caller's owner walk and this one (the window closes on the update after the last counted
        // frame), so both describe the same frame.
        Common::ResultStr<std::vector<AllocationNameBytes>> other =
             ReadAllocatorLargest( MemoryOwner::Other, kWindowOtherNames );
        const std::lock_guard lock( g_Watch.WindowMutex );
        if ( !g_Watch.WindowIsOpen )
            return;
        g_Watch.LastWindowOther.clear();
        g_Watch.LastWindowOtherUnknown.clear();
        // A window no frame sampled is not closed: its split would partition an AllocatedLast nobody read.
        if ( g_Watch.Window.Frames > 0 )
        {
            g_Watch.Window.Close( owners );
            if ( other.IsSuccess() )
                g_Watch.LastWindowOther = other.ExtractValue();
            else
                g_Watch.LastWindowOtherUnknown = other.GetError();
        }
        g_Watch.LastWindow   = g_Watch.Window;
        g_Watch.WindowIsOpen = false;
    }

    void MemoryWatch::DiscardWindow()
    {
        const std::lock_guard lock( g_Watch.WindowMutex );
        if ( !g_Watch.WindowIsOpen )
            return;
        g_Watch.LastWindow   = MemoryWindow{};
        g_Watch.LastWindowOther.clear();
        g_Watch.LastWindowOtherUnknown.clear();
        g_Watch.WindowIsOpen = false;
    }

    MemoryWindow MemoryWatch::LastWindow()
    {
        const std::lock_guard lock( g_Watch.WindowMutex );
        return g_Watch.LastWindow;
    }

    std::vector<std::string> MemoryWatch::LastWindowOtherRows()
    {
        const std::lock_guard    lock( g_Watch.WindowMutex );
        std::vector<std::string> rows;
        if ( !g_Watch.LastWindow.Closed )
            return rows;
        if ( !g_Watch.LastWindowOtherUnknown.empty() )
        {
            rows.push_back( std::format( "memory window other: unknown ({})", g_Watch.LastWindowOtherUnknown ) );
            return rows;
        }
        rows.reserve( g_Watch.LastWindowOther.size() );
        for ( const AllocationNameBytes& name : g_Watch.LastWindowOther )
            rows.push_back( std::format( "memory window other: {} x{} {:.1f} MB",
                                         name.Name.empty() ? std::string( "(unnamed)" ) : name.Name, name.Count,
                                         static_cast<double>( name.Bytes ) / ( 1024.0 * 1024.0 ) ) );
        return rows;
    }

    void MemoryWatch::ResetForTest()
    {
        g_Watch.Frames.store( 0, std::memory_order_relaxed );
        g_Watch.BaselineResident.store( 0, std::memory_order_relaxed );
        g_Watch.BaselineDeviceUsage.store( 0, std::memory_order_relaxed );
        g_Watch.PeakResident.store( 0, std::memory_order_relaxed );
        g_Watch.PeakDeviceUsage.store( 0, std::memory_order_relaxed );
        g_Watch.LastBindless.store( 0, std::memory_order_relaxed );
        g_Watch.LastDeviceUsage.store( 0, std::memory_order_relaxed );
        g_Watch.LastDeviceBudget.store( 0, std::memory_order_relaxed );

        const std::lock_guard lock( g_Watch.WindowMutex );
        g_Watch.WindowIsOpen = false;
        g_Watch.Window       = MemoryWindow{};
        g_Watch.LastWindow   = MemoryWindow{};
        g_Watch.LastWindowOther.clear();
        g_Watch.LastWindowOtherUnknown.clear();
    }

} // namespace Desert::Graphic
