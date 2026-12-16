#include "HostHeap.hpp"

#include <Common/Core/JobSystem.hpp>

#if defined( _WIN32 )
// clang-format off
#include <windows.h>
// clang-format on
#endif

namespace Common::Memory
{
    void CollectHostHeapOfThisThread() noexcept
    {
#if defined( _WIN32 )
        // THE SAME SEAM AS ReadProcessAllocator (Common/Utilities/ProcessMemory.cpp): mimalloc is asked through
        // the loaded DLL, never linked, so a build without it (DESERT_MIMALLOC off, Debug) compiles the same
        // source and this is a no-op there. Looked up per call: a trim is an event at a transition, two lookups
        // are nothing beside the collection itself, and a cached pointer would be a static nobody owns.
        const HMODULE mimalloc = ::GetModuleHandleW( L"mimalloc.dll" );
        if ( mimalloc == nullptr )
            return;
        using CollectFn      = void( __cdecl* )( bool );
        const FARPROC symbol = ::GetProcAddress( mimalloc, "mi_collect" );
        if ( symbol == nullptr )
            return;
        // force = true: this thread's free pages and its abandoned segments are returned now, and the arenas'
        // pending purges run at once instead of after the purge delay (ThirdParty/mimalloc/src/heap.c:181,
        // arena.c `_mi_arenas_collect( force )`).
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - GetProcAddress's own type erasure
        reinterpret_cast<CollectFn>( symbol )( true );
#endif
    }

    uint64_t TrimHostHeap( JobSystem& jobs ) noexcept
    {
        CollectHostHeapOfThisThread();
        return jobs.RaiseHostHeapTrim();
    }
} // namespace Common::Memory
