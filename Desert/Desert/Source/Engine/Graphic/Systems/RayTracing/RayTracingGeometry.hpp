#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Geometry/MeshTypes.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingLayout.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Desert::Graphic
{
    class IndexBuffer;
    class VertexBuffer;
} // namespace Desert::Graphic

// THE BLAS BUILD INPUT OF A STATIC MESH (UE FRayTracingGeometryInitializer + its segments), device-free. One
// geometry per submesh, all reading the mesh's ONE vertex buffer and ONE index buffer — the same buffers the
// raster draw binds (MeshBufferUsage gives them the build-input usage where the device has acceleration
// structures). LOD 0 unless the key names a coarser RT-LOD (RayTracingSubmeshMasks::Lod: ISM / foliage instances
// far enough that a coarser level's measured error is below the ray-tracing threshold, RayTracingFoliage.hpp;
// UE: the ray-tracing LOD of a static mesh / Nanite fallback). The Vulkan object (VkAccelerationStructureGeometryTrianglesDataKHR +
// VkAccelerationStructureBuildRangeInfoKHR per entry) is a mapping of this and nothing more.
namespace Desert::Graphic::RayTracing
{
    // The position attribute's encoding in the vertex buffer. Vertex::Position is three floats at offset 0;
    // a quantized vertex format adds a value here and the Vulkan mapping follows (R16G16B16A16_SNORM, ...).
    enum class RayTracingVertexFormat : uint8_t
    {
        Float3,
    };

    // Index width in the index buffer. The engine's index buffers are uint32 (Desert::Index, LODRange units).
    enum class RayTracingIndexType : uint8_t
    {
        UInt32,
    };

    struct RayTracingGeometrySegment
    {
        RayTracingVertexFormat VertexFormat   = RayTracingVertexFormat::Float3;
        uint32_t               VertexStride   = 0; // bytes between two positions
        uint32_t               PositionOffset = 0; // bytes from a vertex's start to its position
        uint32_t FirstVertex          = 0; // the submesh's base vertex (VkAccelerationStructureBuildRangeInfoKHR)
        uint32_t MaxVertex            = 0; // highest vertex addressed (index + FirstVertex): Vulkan maxVertex
        RayTracingIndexType IndexType = RayTracingIndexType::UInt32;
        uint32_t            IndexByteOffset = 0; // primitiveOffset: bytes into the index buffer
        uint32_t            PrimitiveCount  = 0; // triangles
        // The submesh this geometry is: what a hit's geometry index maps back to (its material slot). Not the
        // segment's position, because a hidden submesh contributes no segment and shifts the ones after it.
        uint32_t SubmeshIndex = 0;
        // OPAQUE: a hit is final (no any-hit). Not opaque: every candidate goes to the alpha test, once per
        // primitive (NO_DUPLICATE_ANY_HIT) - a Masked section material (UE !bForceOpaque) or a landscape tile's
        // cells that touch a hole; ray queries alpha-test its candidates (RayQueryVisibility.glslh).
        bool Opaque                                               = true;
        bool operator==( const RayTracingGeometrySegment& ) const = default;
    };

    // Is submesh @p index hidden by @p hiddenSubmeshes (MeshComponent::HiddenSubmeshes: bit i = submesh i hidden)?
    // The mask holds 64 submeshes; one past that cannot be hidden and is visible, as at draw.
    [[nodiscard]] constexpr bool IsSubmeshHidden( const uint64_t hiddenSubmeshes, const std::size_t index )
    {
        return index < 64u && ( hiddenSubmeshes >> index & 1ull ) != 0;
    }

    // WHAT A BLAS OF A MESH IS BUILT FROM BESIDES THE MESH (UE: the sections' bVisibleInRayTracing and each
    // section material's blend mode, both baked into FRayTracingGeometry segments). Two BLASes of one mesh with
    // equal masks are the same BLAS, so this is the key of every BLAS cache (variants, procedural, skin cache):
    // a section whose material turns masked changes NonOpaque and so gets a BLAS built with that segment
    // non-opaque. A submesh past the 64th is visible and opaque, as at draw.
    struct RayTracingSubmeshMasks
    {
        uint64_t Hidden    = 0; // bit i = submesh i has no segment (MeshComponent::HiddenSubmeshes, other slots)
        uint64_t NonOpaque = 0; // bit i = submesh i's segment runs the alpha test (its section material is Masked)
        // RT-FOLIAGE-BLAS: the level of detail the segments are cut from (RayTracingLodRange per submesh). 0 = the
        // full-detail surface, the mesh's own BLAS; a coarser level is a variant shared by every instance that
        // selected it (RayTracingFoliage.hpp), so the key of every BLAS cache carries it with the masks.
        uint8_t Lod = 0;

        bool operator==( const RayTracingSubmeshMasks& ) const = default;
    };

    // Does @p submesh contribute a segment at all: at least one LOD-0 triangle and a vertex range. The one rule
    // DescribeMeshGeometry and the gather's per-segment records both apply, so a hit's geometry index and its
    // record agree.
    [[nodiscard]] inline bool HasRayTracingSegment( const Submesh& submesh )
    {
        const uint32_t indexCount = submesh.LODs.empty() ? submesh.IndexCount : submesh.LODs[0].IndexCount;
        return indexCount / 3u > 0 && submesh.VertexCount > 0;
    }

    // THE INDEX RANGE A BLAS AT LEVEL @p lod CUTS FROM @p submesh: LODs[lod] clamped to the submesh's coarsest level,
    // and below that the finest level that still holds a triangle - so a submesh with a LOD-0 segment has one at
    // every level, and a hit's geometry index maps to the same record whatever level the BLAS was built at. A
    // submesh with no LOD chain (procedural) answers its own range at every level.
    [[nodiscard]] inline LODRange RayTracingLodRange( const Submesh& submesh, const uint32_t lod )
    {
        if ( submesh.LODs.empty() )
            return LODRange{ submesh.IndexOffset, submesh.IndexCount };
        std::size_t level = std::min<std::size_t>( lod, submesh.LODs.size() - 1u );
        while ( level > 0u && submesh.LODs[level].IndexCount / 3u == 0u )
            --level;
        return submesh.LODs[level];
    }

    // Every submesh with at least one triangle at LOD 0 that @p hiddenSubmeshes does not hide, in submesh order
    // (UE: a section hidden in ray tracing has no segment, so a ray passes where the raster draws nothing). A
    // submesh with no LOD chain (procedural meshes) uses its own index range, which IS its LOD 0 (Submesh::LODs
    // comment). A trailing partial triangle (IndexCount not a multiple of 3) is not a triangle and is not counted.
    // The vertex layout a BLAS reads positions from: the mesh's own vertex buffer (Desert::Vertex) for a static
    // mesh, the skin pass's packed positions for a deformed one.
    struct RayTracingVertexLayout
    {
        uint32_t Stride         = 0;
        uint32_t PositionOffset = 0;
    };

    inline constexpr RayTracingVertexLayout kStaticMeshVertexLayout{
         static_cast<uint32_t>( sizeof( Vertex ) ), static_cast<uint32_t>( offsetof( Vertex, Position ) ) };
    // UE's skin cache output for ray tracing: one float3 position per vertex, nothing else, in the mesh's own
    // vertex order — so the mesh's index buffer and its submeshes' vertex ranges address it unchanged.
    inline constexpr RayTracingVertexLayout kDeformedPositionLayout{ static_cast<uint32_t>( sizeof( glm::vec3 ) ),
                                                                     0u };

    [[nodiscard]] inline std::vector<RayTracingGeometrySegment>
    DescribeMeshGeometry( std::span<const Submesh> submeshes, const RayTracingSubmeshMasks& masks,
                          const RayTracingVertexLayout layout )
    {
        std::vector<RayTracingGeometrySegment> segments;
        segments.reserve( submeshes.size() );
        for ( std::size_t index = 0; index < submeshes.size(); ++index )
        {
            const Submesh& submesh = submeshes[index];
            if ( IsSubmeshHidden( masks.Hidden, index ) || !HasRayTracingSegment( submesh ) )
                continue;
            const LODRange range       = RayTracingLodRange( submesh, masks.Lod );
            const uint32_t indexOffset = range.IndexOffset;
            const uint32_t triangles   = range.IndexCount / 3u;

            RayTracingGeometrySegment segment;
            segment.VertexFormat    = RayTracingVertexFormat::Float3;
            segment.VertexStride    = layout.Stride;
            segment.PositionOffset  = layout.PositionOffset;
            segment.FirstVertex     = submesh.VertexOffset;
            segment.MaxVertex       = submesh.VertexOffset + submesh.VertexCount - 1u;
            segment.IndexType       = RayTracingIndexType::UInt32;
            segment.IndexByteOffset = indexOffset * static_cast<uint32_t>( sizeof( uint32_t ) );
            segment.PrimitiveCount  = triangles;
            segment.SubmeshIndex    = static_cast<uint32_t>( index );
            segment.Opaque          = !IsSubmeshHidden( masks.NonOpaque, index );
            segments.push_back( segment );
        }
        return segments;
    }

    [[nodiscard]] inline std::vector<RayTracingGeometrySegment>
    DescribeStaticMeshGeometry( std::span<const Submesh> submeshes, const RayTracingSubmeshMasks& masks )
    {
        return DescribeMeshGeometry( submeshes, masks, kStaticMeshVertexLayout );
    }

    // A skinned mesh's per-frame BLAS input (UE dynamic geometry): the same submesh rule over the skin pass's
    // packed positions, with the instance's own hidden mask — the BLAS is the instance's, so it can leave out what
    // that instance hides and with its own sections' opacity.
    [[nodiscard]] inline std::vector<RayTracingGeometrySegment>
    DescribeDeformedMeshGeometry( std::span<const Submesh> submeshes, const RayTracingSubmeshMasks& masks )
    {
        return DescribeMeshGeometry( submeshes, masks, kDeformedPositionLayout );
    }

    // A BAKED OPACITY MICROMAP OF ONE NON-OPAQUE SEGMENT (RT-OMM-SER; UE FRayTracingGeometrySegment's OMM): the
    // buffers Programs/RayTracing/OpacityMicromapBake.shader wrote on the GPU, named by device address, for the
    // BLAS build to turn into a VkMicromapEXT and attach to that segment's geometry. Built only where the catalog
    // offers RayTracingFeature::OpacityMicromap; elsewhere no input carries one and every candidate of a
    // non-opaque segment reaches the alpha test, as before.
    struct RayTracingSegmentOpacityMicromap
    {
        uint32_t Segment       = 0; // index into RayTracingMeshInput::Segments (a non-opaque one)
        uint32_t TriangleCount = 0; // == that segment's PrimitiveCount
        uint64_t DataAddress      = 0; // 64 B of 2-bit states per triangle (kOpacityMicromapLevel 4)
        uint64_t TrianglesAddress = 0; // VkMicromapTriangleEXT per triangle
        uint64_t IndexAddress     = 0; // uint32 per triangle: its micromap triangle or a special index
        // Holds the three buffers until the build that reads them has finished on the GPU.
        std::shared_ptr<void> Owner;
    };

    // THE DEVICE-LEVEL BLAS INPUT OF ONE MESH (UE FRayTracingGeometryInitializer): the buffers a build reads and
    // the segments over them (vertex stride, position offset and format, index type, per-segment ranges, opaque).
    // The RenderCore builders take this and nothing above it; the side that knows the mesh fills it
    // (Engine/Graphic/Render/RayTracingMeshInput.hpp), so the API layer never includes Mesh or SkinnedMesh.
    struct RayTracingMeshInput
    {
        // The mesh's vertex buffer: what a static / procedural BLAS reads positions from, and what the skin pass
        // reads for a deformed one (its BLAS reads the cached positions instead).
        std::shared_ptr<VertexBuffer> Vertices;
        std::shared_ptr<IndexBuffer>  Indices;
        // Where the mesh's data begins in each (MeshGeometry: a GeometryPool arena holds many meshes). Segments
        // stay mesh-relative; every device address of these buffers adds its offset, and is read when it is
        // used, never cached across frames (a pool arena that grows changes its VkBuffer).
        uint64_t VertexByteOffset = 0;
        uint64_t IndexByteOffset  = 0;
        // Vertices in Vertices: a deformed BLAS sizes its cached positions by it (a static input leaves it 0).
        uint32_t VertexCount = 0;
        // Empty: nothing to build (no visible triangle, or a skinned mesh asked for a static BLAS).
        std::vector<RayTracingGeometrySegment> Segments;
        // The baked micromaps of non-opaque segments (at most one per segment); empty = a BLAS without micromaps.
        std::vector<RayTracingSegmentOpacityMicromap> Micromaps;
    };

    // Which level an acceleration structure is. The ledger keeps the two under their own kinds (a mesh BLAS and a
    // view TLAS answer different questions), and this is the one place the level picks the kind.
    enum class AccelerationStructureLevel : uint8_t
    {
        Bottom,
        Top,
    };

    // THE LEDGER ROW OF AN ACCELERATION STRUCTURE'S STORAGE. The device object holds the returned token from the
    // moment its storage is allocated to the moment that storage is released: destroying (or resetting) the token
    // is the release, so a BLAS dropped with its mesh or a TLAS reallocated for a larger scene cannot leave a row
    // behind. @p bytes is the allocation's device footprint (VulkanAllocator::AllocationSize). The owner is the
    // attribution scope the build runs in (the scene renderer's).
    [[nodiscard]] inline ResourceOwnership
    RecordAccelerationStructureMemory( const AccelerationStructureLevel level, const std::size_t bytes )
    {
        const ResourceKind kind = level == AccelerationStructureLevel::Bottom
                                       ? ResourceKind::BottomLevelAccelerationStructure
                                       : ResourceKind::TopLevelAccelerationStructure;
        return ResourceOwnership::Take( kind, bytes );
    }

    // DEFORM-RT-TRAMPLE: the pressed blade BLASes a grass level builds beside its standing one (press k / K, k
    // = 1..K; GrassBladeRayTracing.hpp). RayTracingGpuInstances.shader holds their addresses in PressLo / PressHi
    // (uvec4): at most 4.
    inline constexpr uint32_t kRayTracingBladePressSteps = 4u;
    static_assert( kRayTracingBladePressSteps >= 1u && kRayTracingBladePressSteps <= 4u );

    // A built BLAS as a ray query's hit sees it (RayTracingSceneMetadata.hpp): the vertex stream the attribute
    // fetch reads (normal, UV), the index buffer the BLAS was built from, and its segments in BLAS geometry order.
    // The attribute stream is the mesh's own vertex buffer (Desert::Vertex) for every kind: a deformed mesh's
    // BLAS reads the skin cache's packed positions, which carry no UV, so its hits read UVs from the mesh's
    // bind-pose stream through the same index buffer (UV does not deform), and state no normal (the bind-pose
    // normal is not the deformed one).
    struct RayTracingGeometryLayout
    {
        uint64_t                                   VertexAddress = 0; // the attribute stream
        uint64_t                                   IndexAddress  = 0;
        uint32_t                                   VertexStride = 0; // bytes between two attribute-stream vertices
        uint32_t                                   NormalOffset = kNoMetadataRecord; // none = no normal
        uint32_t                                   UvOffset     = kNoMetadataRecord; // none = no UV
        std::span<const RayTracingGeometrySegment> Segments;
    };

    // The layout of a BLAS built over a mesh's own buffers: @p deformed = its positions came from the skin cache.
    [[nodiscard]] inline RayTracingGeometryLayout
    MeshAttributeLayout( const uint64_t vertexAddress, const uint64_t indexAddress,
                         std::span<const RayTracingGeometrySegment> segments, const bool deformed )
    {
        RayTracingGeometryLayout layout;
        layout.VertexAddress = vertexAddress;
        layout.IndexAddress  = indexAddress;
        layout.VertexStride  = static_cast<uint32_t>( sizeof( Vertex ) );
        layout.NormalOffset  = deformed ? kNoMetadataRecord : static_cast<uint32_t>( offsetof( Vertex, Normal ) );
        layout.UvOffset      = static_cast<uint32_t>( offsetof( Vertex, TexCoord ) );
        layout.Segments      = segments;
        return layout;
    }

    // What one compaction step of a BLAS did (MEM-BUDGET5 D5): the device bytes of its storage before the step
    // (the build's, sized by the driver's estimate) and after it (the compacted copy's).
    struct RayTracingCompaction
    {
        uint64_t SourceBytes  = 0;
        uint64_t CompactBytes = 0;
    };

    // A built BLAS as the renderer sees it: the address a TLAS instance row points at. The API object behind it
    // (VulkanRayTracingGeometry) owns the acceleration structure and its storage and releases them on the
    // frame-retire rule when the last mesh reference drops.
    class RayTracingGeometryResource
    {
    public:
        virtual ~RayTracingGeometryResource() = default;

        // VkAccelerationStructureInstanceKHR::accelerationStructureReference. Never 0 for a built resource.
        // Read it again whenever GetAddressVersion moved: the resource may replace its storage.
        [[nodiscard]] virtual uint64_t GetDeviceAddress() const = 0;

        // THE VERSION OF GetDeviceAddress (MEM-BUDGET5 D6): raised each time the resource replaces the storage the
        // address names (a static BLAS's compacted copy). A TLAS row encoded at an older version names a structure
        // that is already queued for release, so its owner re-encodes it in the frame that sees the new version.
        // A resource whose rows are encoded anew every frame it is rebuilt (the dynamic targets, built with
        // ALLOW_UPDATE and never compacted) never raises it. Not virtual: every frame reads it once per distinct
        // BLAS a view traces.
        [[nodiscard]] uint64_t GetAddressVersion() const
        {
            return m_AddressVersion.load( std::memory_order_acquire );
        }
        // True from the moment the build that sized a compacted copy has finished on the GPU until the renderer
        // that traces the resource takes the step (RT_Compact). Only a static BLAS (built with ALLOW_COMPACTION)
        // ever sets it. Not virtual, for the same reason as the version.
        [[nodiscard]] bool IsCompactionDue() const
        {
            return m_CompactionDue.load( std::memory_order_acquire );
        }
        // THE COMPACTION STEP (MEM-BUDGET5 D5), on the render thread, once IsCompactionDue: the structure is
        // copied COMPACT into storage of its exact size, the address moves under a new version, and the build's
        // storage goes to the frame-retire queue (frames in flight still trace it). What the structure answers to
        // a ray is unchanged, so the step is const (the storage members are the relocatable representation). The
        // step is taken once: IsCompactionDue is false after it whatever it answered. An error: the copy could not
        // be made; the resource keeps tracing its build storage.
        [[nodiscard]] virtual Common::ResultStr<RayTracingCompaction> RT_Compact() const
        {
            return Common::MakeError<RayTracingCompaction>(
                 "RT_Compact on a BLAS that is never compacted (only a static BLAS sets IsCompactionDue)" );
        }
        // Bytes of the acceleration-structure storage this resource owns (the RT scene stats overlay; the
        // ledger row of the same allocation is the census).
        [[nodiscard]] virtual uint64_t GetMemoryBytes() const = 0;
        // The buffers and segments this BLAS was built from (the metadata's geometry records). Valid while the
        // resource holds its build; a resource with no build answers no segments.
        [[nodiscard]] virtual RayTracingGeometryLayout GetMetadataLayout() const = 0;

    protected:
        // The storage the address names was replaced (RT_Compact): rows encoded before now are stale.
        void RaiseAddressVersion() const
        {
            m_AddressVersion.fetch_add( 1u, std::memory_order_acq_rel );
        }
        // Set by the build's completion (any thread that collects finished submissions), cleared by RT_Compact.
        void SetCompactionDue( const bool due ) const
        {
            m_CompactionDue.store( due, std::memory_order_release );
        }

    private:
        mutable std::atomic<uint64_t> m_AddressVersion{ 0 };
        mutable std::atomic<bool>     m_CompactionDue{ false };
    };
} // namespace Desert::Graphic::RayTracing
