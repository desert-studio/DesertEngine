#include "HostMemoryTag.hpp"

namespace Common::Memory
{
    namespace
    {
        // The calling thread's current tag. Trivially constructed and destroyed (constant-initialised): operator
        // new reads it on a thread's first allocation and after its TLS teardown, before any static constructor.
        thread_local HostMemoryTag t_CurrentTag = HostMemoryTag::Untagged;

        constexpr std::array<std::string_view, kHostMemoryTagCount> kNames{
             "Untagged",   "Boot",          "SceneLoad", "Shaders",
             "MeshAssets", "TextureAssets", "Materials", "OtherAssets" };
        static_assert( kNames.size() == kHostMemoryTagCount, "one census name per HostMemoryTag row" );
    } // namespace

    std::string_view HostMemoryTagName( const HostMemoryTag tag ) noexcept
    {
        const auto index = static_cast<std::size_t>( tag );
        if ( index >= kNames.size() )
            return "NotARow"; // HostMemoryTag::Count or a cast past it: no row carries this name
        return kNames[index];
    }

    HostMemoryScope::HostMemoryScope( const HostMemoryTag tag ) noexcept : m_Previous( t_CurrentTag )
    {
        t_CurrentTag = tag;
    }

    HostMemoryScope::~HostMemoryScope() noexcept
    {
        t_CurrentTag = m_Previous;
    }

    HostMemoryTag CurrentHostMemoryTag() noexcept
    {
        return t_CurrentTag;
    }

    // ReadHostMemory lives beside the rows it sums, in AllocationCounter.cpp: the per-thread slots are written by
    // the operator new / delete replacement there and by nothing else.
} // namespace Common::Memory
