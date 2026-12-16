#pragma once

#include <Engine/Graphic/RDG/RDGAccess.hpp>
#include <Engine/Graphic/RDG/RDGCompileResult.hpp> // ResourceKind
#include <Engine/Graphic/RDG/RDGResources.hpp>

#include <Common/Core/Memory/FrameArena.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// RDG-FAULT1. The setup-time declaration of a pass's shader parameter block: what PassBuilder::Bindings records
// and Builder::Compile validates (ValidatePassBindings) before anything is recorded. Split out of
// RDGPassBindings.hpp because the builder stores these per pass, and RDGPassBindings.hpp itself needs the builder.
namespace Desert::Graphic::RDG
{
    enum class SamplerFilter : uint8_t
    {
        Nearest,
        Linear,
    };

    // How a sampler moves between mips (Vulkan: VkSamplerMipmapMode).
    enum class SamplerMipMode : uint8_t
    {
        Nearest,
        Linear,
    };

    enum class SamplerAddress : uint8_t
    {
        ClampToEdge,
        Repeat,
        MirroredRepeat,
    };

    // The sampler a sampled entry is read with. Every field is given: there is no default-constructed sampler,
    // so a call site cannot bind a texture without saying how it is filtered and addressed (the six-field
    // constructor is the only one, so SamplerDesc is not an aggregate and has no default constructor). Level of
    // detail is unclamped (every mip of the bound view is reachable); a Mip(m) range already limits the view to
    // one mip. Anisotropy is the description's ceiling (1 = off, what the six-field constructor gives); the
    // backend narrows it to the resolved Filtering.Anisotropy level, so a device or tier without anisotropy
    // samples the same description isotropically.
    struct SamplerDesc
    {
        SamplerFilter  MinFilter;
        SamplerFilter  MagFilter;
        SamplerMipMode MipMode;
        SamplerAddress AddressU;
        SamplerAddress AddressV;
        SamplerAddress AddressW;
        uint8_t        MaxAnisotropy;

        constexpr SamplerDesc( SamplerFilter minFilter, SamplerFilter magFilter, SamplerMipMode mipMode,
                               SamplerAddress addressU, SamplerAddress addressV, SamplerAddress addressW )
             : MinFilter( minFilter ), MagFilter( magFilter ), MipMode( mipMode ), AddressU( addressU ),
               AddressV( addressV ), AddressW( addressW ), MaxAnisotropy( 1 )
        {
        }

        // A copy whose anisotropy ceiling is n (0 reads as 1: off).
        [[nodiscard]] constexpr SamplerDesc WithAnisotropy( uint8_t n ) const
        {
            SamplerDesc copy   = *this;
            copy.MaxAnisotropy = n > 1 ? n : uint8_t{ 1 };
            return copy;
        }

        static constexpr SamplerDesc LinearClamp()
        {
            return { SamplerFilter::Linear,       SamplerFilter::Linear,       SamplerMipMode::Linear,
                     SamplerAddress::ClampToEdge, SamplerAddress::ClampToEdge, SamplerAddress::ClampToEdge };
        }
        static constexpr SamplerDesc PointClamp()
        {
            return { SamplerFilter::Nearest,      SamplerFilter::Nearest,      SamplerMipMode::Nearest,
                     SamplerAddress::ClampToEdge, SamplerAddress::ClampToEdge, SamplerAddress::ClampToEdge };
        }
        static constexpr SamplerDesc LinearRepeat()
        {
            return { SamplerFilter::Linear,  SamplerFilter::Linear,  SamplerMipMode::Linear,
                     SamplerAddress::Repeat, SamplerAddress::Repeat, SamplerAddress::Repeat };
        }

        // One value per distinct description: the key of the backend's sampler cache.
        [[nodiscard]] constexpr uint32_t GetKey() const
        {
            return static_cast<uint32_t>( MinFilter ) | ( static_cast<uint32_t>( MagFilter ) << 2 ) |
                   ( static_cast<uint32_t>( MipMode ) << 4 ) | ( static_cast<uint32_t>( AddressU ) << 6 ) |
                   ( static_cast<uint32_t>( AddressV ) << 9 ) | ( static_cast<uint32_t>( AddressW ) << 12 ) |
                   ( static_cast<uint32_t>( MaxAnisotropy ) << 15 );
        }

        friend constexpr bool operator==( const SamplerDesc&, const SamplerDesc& ) = default;
    };

    // What the shader slot is. Checked against the reflected descriptor type by the consumer.
    enum class ShaderResourceKind : uint8_t
    {
        // A separate texture2D / textureCube(Array) (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE), read through a Sampler
        // slot the same pass fills. An element of an arrayed slot is named "<name>[<element>]".
        Texture,
        // A separate `sampler` slot (VK_DESCRIPTOR_TYPE_SAMPLER): the entry's SamplerDesc, no resource. UE's
        // shared sampler state: a few of them serve every Texture input of a pass, which keeps a screen pass under
        // maxPerStageDescriptorSamplers (16 on MoltenVK) however many inputs it reads.
        Sampler,
        StorageTexture, // image2D, one mip
        UniformBuffer,
        StorageBuffer,
        // accelerationStructureEXT (ray query): a TLAS buffer the pass declares as AccelStructRead; the backend
        // binds the acceleration structure that buffer stores, not the buffer.
        AccelerationStructure,
    };

    // RDG-FAULT1. A shader's resource interface as the graph sees it: names and kinds, no set / binding indices
    // (those stay the backend's, resolved at record time). Made from the pipeline's reflection by the backend
    // (Vulkan: MakeShaderBindingLayout, REMAINDER-FAULT1-C0 step C2) when the renderer builds its pass; a value,
    // so validation needs no device and the suite builds one by hand.
    struct ShaderSlot
    {
        std::string        Name;
        ShaderResourceKind Kind = ShaderResourceKind::Texture;
    };

    // FPS-ARCH-BINDINGS: the index of no slot (ShaderBindingLayout::FindSlot, DeclaredBindingEntry::Slot).
    inline constexpr uint32_t kNoShaderSlot = ~0u;

    // FPS-ARCH-BINDINGS (UE FShaderParameterMap / the parameter struct's layout, bound once per shader): a layout
    // is indexed ONCE when it is made (MakeIndexedLayout, the backend's GetBindingLayout), so a block declares an
    // entry by the slot's index and nothing compares a slot name per pass, per frame.
    struct ShaderBindingLayout
    {
        std::string             ShaderName;            // what an error names: the shader's own name
        std::vector<ShaderSlot> Slots{};               // every resource slot the shader declares
        uint32_t                PushConstantBytes = 0; // the declared range; 0 = the shader declares none
        // (HashShaderName( Slots[i].Name ), i) by hash: filled by IndexShaderBindingLayout, never by hand.
        std::vector<std::pair<uint64_t, uint32_t>> ByHash{};
        // The backend's own table this layout was derived from (Vulkan: the shader's RdgSlotTable), or null for a
        // layout written by a renderer. Same table = the layout's slot index IS the backend's slot index, so the
        // record walks indices only; a layout of another table (a hand layout, a program reloaded since the
        // pass was declared) is placed by the entry's name hash against the program's current table.
        std::shared_ptr<const void> Backend{};

        // The index in Slots of the slot whose name hashes to @p hash and is @p name, or kNoShaderSlot.
        [[nodiscard]] uint32_t FindSlot( uint64_t hash, std::string_view name ) const noexcept;
    };

    // Fills @p layout.ByHash from its slots. Every layout handed to the graph is indexed: an unindexed one finds
    // no slot, and ValidatePassBindings refuses its block naming the first entry.
    void IndexShaderBindingLayout( ShaderBindingLayout& layout );
    // The kept, indexed form of a layout a renderer writes by hand (its static slot list).
    [[nodiscard]] std::shared_ptr<const ShaderBindingLayout> MakeIndexedLayout( ShaderBindingLayout layout );

    // What the other route (the material, or a pipeline's own setters for asset textures) fills for the draw, as
    // known when the pass is declared: the slots holding a real resource and whether it gives the push constants.
    struct OtherRouteFill
    {
        std::vector<std::string> Slots;
        bool                     PushConstants = false;
    };

    // ROUTEFILL: the fill of a route that fills nothing - one object for the process, shared by every block
    // that declares it (a pass with no material and no pipeline setters), so declaring one allocates nothing.
    // A block holds its fill by pointer, like its layout: the pipeline (VulkanPipelineCompute::GetRouteFill)
    // and the material (MaterialExecutor::GetRouteFill) hand out the fill they keep, rebuilt only when what it
    // is made of changes, never per pass.
    [[nodiscard]] inline const std::shared_ptr<const OtherRouteFill>& NoOtherRouteFill()
    {
        static const std::shared_ptr<const OtherRouteFill> kNothing = std::make_shared<const OtherRouteFill>();
        return kNothing;
    }

    // One entry of a declared block: the resource, the access it declares for the pass, and the shader slot.
    // CPU-RDG-ALLOC (UE: FRDGBuilder keeps parameter structs and names in its allocator, never heap strings):
    // ShaderName VIEWS the slot name - in a graph, characters the builder copied into its frame arena
    // (BindingBlockBuilder, "<Name>" or "<Name>[<Element>]"), so it lives exactly as long as the block; a block
    // built by hand outside a graph views storage its owner keeps (a literal, a kept layout's slot name).
    // CPU-COMPILE-KEY: FNV-1a 64 of a slot name, streamable - ContinueShaderNameHash( HashShaderName( "A" ), "[2]"
    // ) equals HashShaderName( "A[2]" ) - so an element's hash continues its array's name hash, computed once when
    // the parameter constant is made (ShaderParameterOf is constexpr), never per frame from the characters.
    inline constexpr uint64_t kShaderNameHashSeed = 0xCBF29CE484222325ull;

    [[nodiscard]] constexpr uint64_t ContinueShaderNameHash( uint64_t hash, std::string_view text ) noexcept
    {
        for ( const char c : text )
        {
            hash ^= static_cast<uint8_t>( c );
            hash *= 0x100000001B3ull;
        }
        return hash;
    }

    [[nodiscard]] constexpr uint64_t HashShaderName( std::string_view name ) noexcept
    {
        return ContinueShaderNameHash( kShaderNameHashSeed, name );
    }

    // The hash of "<name>[<element>]" from the hash of <name>: the bracket and the decimal digits only.
    [[nodiscard]] constexpr uint64_t HashShaderNameElement( uint64_t nameHash, uint32_t element ) noexcept
    {
        char     digits[10] = {};
        uint32_t count      = 0;
        do
        {
            digits[count++] = static_cast<char>( '0' + element % 10u );
            element /= 10u;
        } while ( element != 0 );
        uint64_t hash = ContinueShaderNameHash( nameHash, "[" );
        while ( count != 0 )
            hash = ContinueShaderNameHash( hash, std::string_view( &digits[--count], 1 ) );
        return ContinueShaderNameHash( hash, "]" );
    }

    struct DeclaredBindingEntry
    {
        std::string_view           ShaderName;
        // CPU-COMPILE-KEY: HashShaderName( ShaderName ), made with the name (BindingBlockBuilder, from the
        // parameter's constexpr hash): what the compile cache key adds for the slot instead of the characters.
        // Second, so a positional initializer that forgets it does not compile.
        uint64_t                   NameHash = 0;
        ShaderResourceKind         Kind     = ShaderResourceKind::Texture;
        ResourceKind               Resource = ResourceKind::Texture;
        uint32_t                   Index    = kInvalidResource;
        Access                     Declared = Access::None;
        SubresourceRange           Range    = SubresourceRange::All();
        std::optional<SamplerDesc> Sampler; // Sampler only
        // FPS-ARCH-BINDINGS: the index of the slot in the block's Layout->Slots, found once when the entry is
        // declared (BindingBlockBuilder); kNoShaderSlot when the layout has no such slot (refused by Validate).
        uint32_t Slot = kNoShaderSlot;
    };

    struct DeclaredBindingBlock
    {
        // Shared and const: a renderer hands the graph the layout it keeps (RDG::LayoutCache) by pointer, no
        // per-frame copy of the slot list; null is refused by ValidatePassBindings.
        std::shared_ptr<const ShaderBindingLayout> Layout;
        // Shared and const the same way (NoOtherRouteFill when the other route fills nothing); null is refused by
        // ValidatePassBindings.
        std::shared_ptr<const OtherRouteFill>      Other = NoOtherRouteFill();
        // CPU-RDG-ALLOC: in the graph's arena (PassBuilder::Bindings gives the allocator), released by the
        // builder's Reset with the pass record; default-constructed (a block built by hand) it is the heap.
        Common::Memory::ArenaVector<DeclaredBindingEntry> Entries;
        uint32_t                                   PushConstantBytes = 0; // what the exec will push
    };

    // A declared block of one pass: the exec's handle to it. Meaningless outside the graph that declared it.
    struct BindingBlockRef
    {
        uint32_t Pass  = ~0u;
        uint32_t Block = ~0u;
    };

} // namespace Desert::Graphic::RDG
