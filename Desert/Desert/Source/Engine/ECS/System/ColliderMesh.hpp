#pragma once


#include <algorithm>
#include <cstdint>
#include <vector>
#include <Engine/Assets/Common.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>

namespace Desert::ECS
{
    // The points and triangles a Mesh / ConvexHull collider is cooked from, in body space.
    struct ColliderMesh
    {
        std::vector<glm::vec3> Points; // world scale applied: the body's transform carries none
        std::vector<uint32_t>  Indices;
    };

    enum class ColliderMeshSource
    {
        None,
        RuntimeMesh,
        Primitive,
        Asset,
    };

    // UE's rule: the collider is the thing on screen, so its source is picked in the order MeshECSSystem draws
    // the StaticMesh — the edited mesh over the primitive over the asset.
    inline ColliderMeshSource PickColliderMeshSource( const StaticMeshComponent& mesh )
    {
        if ( mesh.GetRuntimeMesh() )
            return ColliderMeshSource::RuntimeMesh;
        if ( mesh.GetPrimitive().has_value() )
            return ColliderMeshSource::Primitive;
        if ( !mesh.GetMeshHandle().IsNull() )
            return ColliderMeshSource::Asset;
        return ColliderMeshSource::None;
    }

    // Vertices carry `.Position`, triangles `.V1/.V2/.V3` — the shape shared by DynamicMesh and StaticMeshAsset.
    template <typename Vertices, typename Triangles>
    ColliderMesh BuildColliderMesh( const Vertices& vertices, const Triangles& triangles, const glm::vec3& scale )
    {
        ColliderMesh out;
        out.Points.reserve( vertices.size() );
        for ( const auto& v : vertices )
            out.Points.push_back( v.Position * scale );
        out.Indices.reserve( triangles.size() * 3u );
        for ( const auto& t : triangles )
            out.Indices.insert( out.Indices.end(), { t.V1, t.V2, t.V3 } );
        return out;
    }

    // A mesh asset as the renderer draws it: each submesh's indices are local to its VertexOffset (drawn with
    // baseVertex = VertexOffset) and its vertices are placed by Submesh.Transform before the entity's pose, so the
    // collider bakes both and reads one global list.
    template <typename Vertices, typename Triangles, typename Submeshes>
    ColliderMesh BuildSubmeshColliderMesh( const Vertices& vertices, const Triangles& triangles,
                                           const Submeshes& submeshes, const glm::vec3& scale )
    {
        ColliderMesh out;
        out.Points.resize( vertices.size() );
        for ( const auto& sm : submeshes )
        {
            const uint32_t end = std::min<uint32_t>( sm.VertexOffset + sm.VertexCount,
                                                     static_cast<uint32_t>( vertices.size() ) );
            for ( uint32_t v = sm.VertexOffset; v < end; ++v )
                out.Points[v] = glm::vec3( sm.Transform * glm::vec4( vertices[v].Position, 1.0f ) ) * scale;
            for ( uint32_t t = 0; t < sm.IndexCount / 3; ++t )
            {
                const auto& tri = triangles[sm.IndexOffset / 3 + t];
                out.Indices.insert( out.Indices.end(), { tri.V1 + sm.VertexOffset, tri.V2 + sm.VertexOffset,
                                                         tri.V3 + sm.VertexOffset } );
            }
        }
        return out;
    }
} // namespace Desert::ECS
