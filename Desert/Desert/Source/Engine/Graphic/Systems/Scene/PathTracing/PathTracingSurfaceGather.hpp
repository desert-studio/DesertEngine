#pragma once

#include <Engine/Graphic/Systems/Scene/Decals/DecalRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracingMedia.hpp>

#include <Common/Core/ResultStr.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

// THE PATH TRACER'S SURFACE GATHER (NG-PT-REF rev 2, package C): the frame's decals as the flat records and the
// decal grid of PathTracingMedia.hpp, read by Common/PathTracingSurfaceExt.glslh, and the scene's subsurface
// switch. Pure: no GPU, no registry, no clock - the caller hands over what the scene renderer already holds for
// the raster (the DecalProxy list DecalRenderer::Add received, PostProcessSettings::SubsurfaceScattering), so the
// path tracer and the raster read one copy of every value.
//
// UE (PathTracingDecals.ush EvaluateDecals, RayTracingDecalGrid.ush) finds the decals over a hit through a world
// grid of decal ids and calls each decal material's callable shader in sort order. Here:
//   - the records keep the raster's order, (SortOrder, entity id) (DecalRenderer::PrepareFrame), so a cell's ids,
//     written in record order, ascend in sort order and the shader's walk stacks them as the DBuffer does;
//   - the distance fade is the raster's (UE: from FadeStart over FadeLength, times the source's own opacity),
//   taken
//     against the camera here, once per frame, into Fade.z; a decal it fades out is not recorded, as the raster
//     draws none. The screen-size cull is the raster's level of detail, not what the scene is: the reference keeps
//     the small decals;
//   - the grid has the light grid's layout (PathTracingLightGridCell: min corner and cell side, cells x fastest),
//     spans the decals' world bounds and holds [count, ids...] per cell in DecalGridSize.w + 1 words.
// Record layout (PathTracingMedia.glslh PathTracingDecalRecord): Material = (material row, callable index, channel
// mask, SortOrder biased to unsigned); Fade = (fade start cm, fade length cm, the faded opacity, edge fade) - the
// shader reads z and w, x and y are the source's numbers the contract names (hashed with the record).
namespace Desert::Graphic::PathTracing
{
    // The decal grid's bounds: at most this many cells along the longest side, and at most this many words in all
    // (4 MB); a grid over the word budget halves its resolution until it fits.
    inline constexpr uint32_t kPathTracingDecalGridCellsPerSide = 32u;
    inline constexpr size_t   kPathTracingDecalGridMaxWords     = size_t( 1 ) << 20;
    // The decals one frame traces (UE: the decal grid's own cap); more is refused by count, never cut.
    inline constexpr size_t kPathTracingMaxDecals = 1024u;
    // A decal material with no callable cell in the path tracer's pipeline.
    inline constexpr uint32_t kPathTracingNoDecalCallable = std::numeric_limits<uint32_t>::max();

    // One decal's material as the path tracer's pipeline compiled it: its index in the callable region (the
    // material's decal cell - not emitted yet, the engine has no callable stage), its material row and the channels its
    // shader writes (the material's DecalChannels, Core::Formats::DecalChannel bits).
    struct PathTracingDecalCallable
    {
        uint32_t Index       = kPathTracingNoDecalCallable;
        uint32_t MaterialRow = 0u;
        uint32_t Channels    = 0u;
    };

    // What the scene renderer holds for this frame.
    struct PathTracingSurfaceSources
    {
        std::span<const System::DecalProxy>       Decals;                 // as DecalRenderer::Add received them
        std::span<const PathTracingDecalCallable> Callables;              // one per Decals entry, same order
        glm::vec3                                 CameraPosition{ 0.0f }; // cm: the distance fade's eye
        bool SubsurfaceScattering = true; // PostProcessSettings::SubsurfaceScattering
    };

    namespace SurfaceGatherDetail
    {
        inline uint64_t HashBytes( uint64_t seed, const void* data, size_t size )
        {
            const uint64_t bytes =
                 std::hash<std::string_view>{}( std::string_view( static_cast<const char*>( data ), size ) );
            return seed ^ ( bytes + 0x9e3779b97f4a7c15ull + ( seed << 6 ) + ( seed >> 2 ) );
        }

        struct Candidate
        {
            const System::DecalProxy* Proxy = nullptr;
            PathTracingDecalRecord    Record;
            glm::vec3                 BoundsMin{ 0.0f };
            glm::vec3                 BoundsMax{ 0.0f };
        };

        // The cells [first, last] a world box covers along each axis, clamped to the grid.
        inline void CellRange( const glm::vec3& boundsMin, const glm::vec3& boundsMax, const glm::vec3& origin,
                               float side, const glm::uvec3& cells, glm::uvec3& first, glm::uvec3& last )
        {
            const glm::vec3 lo = glm::floor( ( boundsMin - origin ) / side );
            const glm::vec3 hi = glm::floor( ( boundsMax - origin ) / side );
            const glm::vec3 top( cells - glm::uvec3( 1u ) );
            first = glm::uvec3( glm::clamp( lo, glm::vec3( 0.0f ), top ) );
            last  = glm::uvec3( glm::clamp( hi, glm::vec3( 0.0f ), top ) );
        }
    } // namespace SurfaceGatherDetail

    /**
     * Fill the surface group of @p media: Surfaces.Decals and Surfaces.DecalGrid, the DecalGrid / DecalGridSize
     * uniforms, Counts.y (records) and Counts.w (1: subsurface on), and fold the group into media.Hash.
     *
     * @return an error naming what the path tracer cannot represent - a decal whose material has no callable cell,
     * more decals than kPathTracingMaxDecals - the frame must not be traced over it.
     */
    [[nodiscard]] inline Common::BoolResultStr GatherPathTracingSurfaces( const PathTracingSurfaceSources& sources,
                                                                          PathTracingMediaInputs&          media )
    {
        PathTracingMediaUniforms& u = media.Uniforms;
        media.Surfaces.Decals.clear();
        media.Surfaces.DecalGrid.clear();
        media.Surfaces.Subsurface = sources.SubsurfaceScattering;
        u.DecalGrid               = glm::vec4( 0.0f );
        u.DecalGridSize           = glm::uvec4( 0u );
        u.Counts.y                = 0u;
        u.Counts.w                = sources.SubsurfaceScattering ? 1u : 0u;

        if ( sources.Callables.size() != sources.Decals.size() )
            return Common::MakeError<bool>(
                 std::format( "path tracing: {} decals came with {} decal callables - one "
                              "per decal is the gather's input",
                              sources.Decals.size(), sources.Callables.size() ) );

        std::vector<SurfaceGatherDetail::Candidate> candidates;
        candidates.reserve( sources.Decals.size() );
        for ( size_t i = 0; i < sources.Decals.size(); ++i )
        {
            const System::DecalProxy&       decal    = sources.Decals[i];
            const PathTracingDecalCallable& callable = sources.Callables[i];
            // A box scaled flat has no inside (the raster skips it the same way): nothing projects.
            if ( std::abs( glm::determinant( decal.DecalToWorld ) ) < 1.0e-6f )
                continue;
            const glm::vec3 center( decal.DecalToWorld[3] );
            float           opacity = std::clamp( decal.Opacity, 0.0f, 1.0f );
            if ( decal.FadeLength > 0.0f )
                opacity *=
                     1.0f - std::clamp( ( glm::length( center - sources.CameraPosition ) - decal.FadeStart ) /
                                             decal.FadeLength,
                                        0.0f, 1.0f );
            if ( opacity <= 0.0f )
                continue;
            if ( callable.Index == kPathTracingNoDecalCallable )
                return Common::MakeError<bool>( std::format( "path tracing: the decal of entity {} has no "
                                                             "callable decal cell in the path tracer's pipeline - "
                                                             "its material is not traced",
                                                             decal.EntityId ) );
            // The component may only mask channels off (DecalRenderer::PrepareFrame).
            const uint32_t channels = decal.ChannelMask & callable.Channels;
            if ( channels == 0u )
                continue;

            SurfaceGatherDetail::Candidate candidate;
            candidate.Proxy               = &decal;
            candidate.Record.WorldToDecal = glm::inverse( decal.DecalToWorld );
            candidate.Record.Material =
                 glm::uvec4( callable.MaterialRow, callable.Index, channels,
                             static_cast<uint32_t>( static_cast<int64_t>( decal.SortOrder ) + 0x80000000ll ) );
            candidate.Record.Fade = glm::vec4( decal.FadeStart, decal.FadeLength, opacity, decal.EdgeFade );
            // The unit box's world bounds: the centre plus the absolute columns of the box's linear part.
            const glm::vec3 halfExtent = glm::abs( glm::vec3( decal.DecalToWorld[0] ) ) +
                                         glm::abs( glm::vec3( decal.DecalToWorld[1] ) ) +
                                         glm::abs( glm::vec3( decal.DecalToWorld[2] ) );
            candidate.BoundsMin = center - halfExtent;
            candidate.BoundsMax = center + halfExtent;
            candidates.push_back( candidate );
        }
        if ( candidates.size() > kPathTracingMaxDecals )
            return Common::MakeError<bool>( std::format( "path tracing: {} decals over the frame's {} - the decal "
                                                         "grid's cap",
                                                         candidates.size(), kPathTracingMaxDecals ) );

        // UE SortOrder, then the entity id: the raster's stack order (DecalRenderer::PrepareFrame).
        std::sort( candidates.begin(), candidates.end(),
                   []( const SurfaceGatherDetail::Candidate& a, const SurfaceGatherDetail::Candidate& b )
                   {
                       if ( a.Proxy->SortOrder != b.Proxy->SortOrder )
                           return a.Proxy->SortOrder < b.Proxy->SortOrder;
                       return a.Proxy->EntityId < b.Proxy->EntityId;
                   } );

        if ( !candidates.empty() )
        {
            glm::vec3 boundsMin( std::numeric_limits<float>::max() );
            glm::vec3 boundsMax( std::numeric_limits<float>::lowest() );
            for ( const SurfaceGatherDetail::Candidate& candidate : candidates )
            {
                boundsMin = glm::min( boundsMin, candidate.BoundsMin );
                boundsMax = glm::max( boundsMax, candidate.BoundsMax );
            }
            const glm::vec3 extent = boundsMax - boundsMin;
            float           side   = std::max( std::max( std::max( extent.x, extent.y ), extent.z ) /
                                                    static_cast<float>( kPathTracingDecalGridCellsPerSide ),
                                               1.0f );

            std::vector<uint32_t> cellCounts;
            for ( ;; )
            {
                const glm::uvec3 cells = glm::max( glm::uvec3( glm::ceil( extent / side ) ), glm::uvec3( 1u ) );
                const size_t     cellCount = size_t( cells.x ) * cells.y * cells.z;
                cellCounts.assign( cellCount, 0u );
                uint32_t slots = 0u;
                for ( const SurfaceGatherDetail::Candidate& candidate : candidates )
                {
                    glm::uvec3 first, last;
                    SurfaceGatherDetail::CellRange( candidate.BoundsMin, candidate.BoundsMax, boundsMin, side,
                                                    cells, first, last );
                    for ( uint32_t z = first.z; z <= last.z; ++z )
                        for ( uint32_t y = first.y; y <= last.y; ++y )
                            for ( uint32_t x = first.x; x <= last.x; ++x )
                                slots = std::max( slots, ++cellCounts[x + cells.x * ( y + cells.y * z )] );
                }
                const size_t words = cellCount * ( size_t( slots ) + 1u );
                // One cell holds every decal in at most kPathTracingMaxDecals + 1 words: the halving ends.
                if ( words > kPathTracingDecalGridMaxWords && cellCount > 1u )
                {
                    side *= 2.0f;
                    continue;
                }

                std::vector<uint32_t>& grid = media.Surfaces.DecalGrid;
                grid.assign( words, 0u );
                for ( uint32_t id = 0; id < static_cast<uint32_t>( candidates.size() ); ++id )
                {
                    glm::uvec3 first, last;
                    SurfaceGatherDetail::CellRange( candidates[id].BoundsMin, candidates[id].BoundsMax, boundsMin,
                                                    side, cells, first, last );
                    for ( uint32_t z = first.z; z <= last.z; ++z )
                        for ( uint32_t y = first.y; y <= last.y; ++y )
                            for ( uint32_t x = first.x; x <= last.x; ++x )
                            {
                                const size_t base = size_t( x + cells.x * ( y + cells.y * z ) ) * ( slots + 1u );
                                grid[base + 1u + grid[base]] = id;
                                ++grid[base];
                            }
                }
                u.DecalGrid     = glm::vec4( boundsMin, side );
                u.DecalGridSize = glm::uvec4( cells, slots );
                break;
            }

            media.Surfaces.Decals.reserve( candidates.size() );
            for ( const SurfaceGatherDetail::Candidate& candidate : candidates )
                media.Surfaces.Decals.push_back( candidate.Record );
            u.Counts.y = static_cast<uint32_t>( media.Surfaces.Decals.size() );
        }

        uint64_t hash = 0x53524631ull; // "SRF1": the group's seed, so equal bytes of another group do not cancel
        hash          = SurfaceGatherDetail::HashBytes( hash, &u.DecalGrid, sizeof( u.DecalGrid ) );
        hash          = SurfaceGatherDetail::HashBytes( hash, &u.DecalGridSize, sizeof( u.DecalGridSize ) );
        hash          = SurfaceGatherDetail::HashBytes( hash, &u.Counts.w, sizeof( u.Counts.w ) );
        hash          = SurfaceGatherDetail::HashBytes( hash, media.Surfaces.Decals.data(),
                                                        media.Surfaces.Decals.size() * sizeof( PathTracingDecalRecord ) );
        hash          = SurfaceGatherDetail::HashBytes( hash, media.Surfaces.DecalGrid.data(),
                                                        media.Surfaces.DecalGrid.size() * sizeof( uint32_t ) );
        media.Hash ^= hash;
        return Common::MakeSuccess( true );
    }
} // namespace Desert::Graphic::PathTracing
