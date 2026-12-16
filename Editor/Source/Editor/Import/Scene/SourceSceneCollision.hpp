#pragma once

#include <Editor/Import/ImportManager.hpp> // SurfaceBlendMode
#include <Engine/Assets/Serialization/Mesh.hpp>

#include <algorithm>
#include <optional>
#include <span>

#include <glm/glm.hpp>

// WHICH IMPORTED MESH COLLIDES (SourceSceneBuildOptions::MinCollidingSizeCm). Numbers, never names: a mesh
// collides when every material it draws is Opaque (a masked or translucent card - grass, petals - is walked
// through) and its bounds diagonal times its largest placement scale reaches the threshold (a pebble is not
// stood on). The one rule for both forms: a static mesh's Collider and a foliage type's FoliageCollision.
namespace Desert::Editor
{
    // The largest axis scale @p placement applies: the length of its longest basis column.
    [[nodiscard]] inline float LargestPlacementScale( const glm::mat4& placement )
    {
        return std::max( { glm::length( glm::vec3( placement[0] ) ), glm::length( glm::vec3( placement[1] ) ),
                           glm::length( glm::vec3( placement[2] ) ) } );
    }

    // @p blends: the blend of every material @p mesh draws (nullopt = not read, so not known to be Opaque).
    [[nodiscard]] inline bool
    SourceMeshCollides( const Assets::Serialization::MeshAssetData&                               mesh,
                        std::span<const std::optional<::Desert::Core::Formats::SurfaceBlendMode>> blends,
                        std::span<const glm::mat4> placements, const float minCollidingSizeCm )
    {
        if ( blends.empty() || placements.empty() )
            return false;
        for ( const auto& blend : blends )
            if ( !blend || *blend != ::Desert::Core::Formats::SurfaceBlendMode::Opaque )
                return false;
        const auto box = Assets::Serialization::MeshDataBounds( mesh );
        if ( !box )
            return false;
        float scale = 0.0f;
        for ( const glm::mat4& placement : placements )
            scale = std::max( scale, LargestPlacementScale( placement ) );
        return glm::length( box->Max - box->Min ) * scale >= minCollidingSizeCm;
    }
} // namespace Desert::Editor
