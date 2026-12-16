#pragma once

// THE GEOMETRY POOL'S SPAN RULE (MEM-BUDGET2 D18): how many elements of a page one mesh's allocation takes. One
// rule for the pool that takes the spans (GeometryPool::RT_Allocate, GiveBack) and for the scene reservation that
// sums them before the meshes are built (AssetServiceRegistration's closure): the reservation is the closure's
// spans exactly, so it neither falls short of the per-mesh rounding nor keeps a slack nobody uses.

#include <Engine/Graphic/MeshGeometry.hpp>

#include <cstdint>
#include <numeric>

namespace Desert::Graphic
{
    // A span's byte offset is bound as a storage-buffer range by the compute passes that read one mesh's vertices
    // (RDG sub-range imports: displacement, morph, skin cache, procedural BLAS); 256 is the largest
    // minStorageBufferOffsetAlignment the spec allows, so a span starting on it binds on every device.
    inline constexpr uint64_t kGeometrySpanByteAlignment = 256;

    // Elements per allocation granule for an element of @p stride bytes: the smallest count whose bytes are a
    // multiple of kGeometrySpanByteAlignment.
    [[nodiscard]] constexpr uint64_t GeometrySpanGranule( const uint64_t stride )
    {
        return kGeometrySpanByteAlignment / std::gcd( stride, kGeometrySpanByteAlignment );
    }

    // A vertex span starts on a granule of BOTH the arena's vertex stride and the stream stride (one base vertex
    // addresses both buffers).
    [[nodiscard]] constexpr uint64_t GeometryVertexGranule( const GeometryArena arena )
    {
        return std::lcm( GeometrySpanGranule( GeometryArenaVertexStride( arena ) ),
                         GeometrySpanGranule( kGeometryStreamStride ) );
    }

    [[nodiscard]] constexpr uint64_t GeometrySpanRoundUp( const uint64_t value, const uint64_t granule )
    {
        return ( value + granule - 1 ) / granule * granule;
    }

    // The vertices one mesh of @p vertexCount vertices takes in a page of @p arena.
    [[nodiscard]] constexpr uint64_t GeometryVertexSpan( const GeometryArena arena, const uint64_t vertexCount )
    {
        return GeometrySpanRoundUp( vertexCount, GeometryVertexGranule( arena ) );
    }

    // The index elements one mesh takes in an index page: its indices and, right after them in the same span, its
    // cluster words (GeometryPoolRange); a non-indexed mesh takes none.
    [[nodiscard]] constexpr uint64_t GeometryIndexSpan( const uint64_t indexCount,
                                                        const uint64_t clusterWordCount )
    {
        return indexCount == 0 ? 0
                               : GeometrySpanRoundUp( indexCount + clusterWordCount,
                                                      GeometrySpanGranule( kGeometryIndexStride ) );
    }
} // namespace Desert::Graphic
