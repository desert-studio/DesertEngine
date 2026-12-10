#pragma once
// GrassRenderer's file-local helpers, shared by its translation units (GrassRenderer.cpp, GrassVarietyPlanning.cpp,
// GrassBufferPools.cpp, GrassTileSegments.cpp, GrassFramePasses.cpp): the GPU layout constants its programs
// agree on, the cull and placement arithmetic, the pass slot names, and the plan one variety's frame carries.
// Included only by those sources; every function is inline (one definition however the unity batch joins them).
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>

#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Profiler.hpp>
#include <Engine/Core/Device.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/Frustum.hpp>
#include <Engine/Geometry/Mesh.hpp>
#include <Engine/Geometry/MeshBounds.hpp>
#include <Engine/Geometry/StaticMesh.hpp>
#include <Engine/Graphic/DrawCounters.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/Materials/DataDrivenMaterial.hpp>
#include <Engine/Graphic/Materials/MaterialInstance.hpp>
#include <Engine/Graphic/MeshDrawArguments.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/ShaderProtocols/Camera.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Engine/Graphic/TextureStreamingDemand.hpp>
#include <Engine/Graphic/VisibilityCulling.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace Desert::Graphic::System
{
    namespace GrassDetail
    {
        inline constexpr uint32_t kGrassGroupSize       = 8; // GrassGenerate's LocalSize
        inline constexpr uint32_t kFlagRandomRotation   = 1u;
        inline constexpr uint32_t kFlagAlignToSurface   = 2u;
        inline constexpr uint32_t kFlagWeightAttenuates = 4u;
        inline constexpr uint32_t kFlagBlade            = 8u;
        // GRASS-TILE-1, the tile cache (GrassGenerate.shader kTile*, kMode*): a tile's side in cells, a page's
        // records, a tile slot's header words, a record's bytes, the feedback words.
        inline constexpr uint32_t kGrassTileCells         = 32u;
        inline constexpr uint32_t kGrassTilePageRecords   = 64u;
        // GRASS-TILE-2: a tile's clusters (GrassGenerate.shader kTileClusters), each one thread group's cells - of the
        // build and of the tile cull (GRASS-TILE-4: one group per cluster, one thread per record); the tile's header
        // is 32 words of the tile, then 8 words per cluster (kTileClusterWord).
        inline constexpr uint32_t kGrassTileClusters =
             ( kGrassTileCells / kGrassGroupSize ) * ( kGrassTileCells / kGrassGroupSize );
        inline constexpr uint32_t kGrassTileHeaderWords   = 32u + kGrassTileClusters * 8u;
        // MEM-BUDGET2 D11: two uvec4 (Common/GrassTileRecord.glslh GrassPackRecord: the root as unorm16 of its
        // cluster's root box, halves, unorm16 and snorm16 draws).
        inline constexpr uint32_t kGrassTileRecordBytes   = 2u * sizeof( glm::uvec4 );
        inline constexpr uint32_t kGrassTileFeedbackWords = 4u;
        inline constexpr uint32_t kGrassTileModeInit      = 0u;
        inline constexpr uint32_t kGrassTileModeFree      = 1u;
        inline constexpr uint32_t kGrassTileModeCount     = 2u;
        inline constexpr uint32_t kGrassTileModeAllocate  = 3u;
        inline constexpr uint32_t kGrassTileModeWrite     = 4u;
        static_assert( kGrassTileCells % kGrassGroupSize == 0u, "a tile is whole thread groups of cells" );
        // UE grass.MaxCreatePerFrame: THE WALKING QUOTA - the tiles a variety builds in one frame while the eye
        // moves without a jump, nearest first (the rest wait, a tile with no slot to take is dropped,
        // GrassRenderer::UpdateTiles). A build is two passes of one thread per cell. It bounds a frame's work, not
        // how long the view takes to settle: that bound is kGrassSettleFrames.
        inline constexpr uint32_t kGrassTileBuildsPerFrame = 64u;
        // GRASS-CUT-SETTLE D3: THE SETTLE BOUND - the frames a variety takes to build every tile that draws short
        // after the eye's last jump (a cut, a teleport), whatever the content and the cull radius. UpdateTiles
        // latches a quota of ceil(short tiles / kGrassSettleFrames), at least kGrassTileBuildsPerFrame, and holds
        // it until no short tile is left (VarietyGpu::TileBuildQuota).
        inline constexpr uint32_t kGrassSettleFrames = 8u;
        static_assert( kGrassSettleFrames > 0u, "the settle bound divides the short tiles" );
        // GRASS-STABLE (UE grass.MaxInstancesPerComponent: a fixed ceiling per component): a tile keeps at most
        // one record per cell, so its kept count (GrassTileRecord.glslh Kept) never passes this.
        inline constexpr uint32_t kGrassTileMaxRecords = kGrassTileCells * kGrassTileCells;
        // GRASS-VRAM-BUDGET-1, THE POOL'S SEGMENTS (GrassLayout.hpp kGrassTileSegmentPages); a tile holds at most
        // kGrassTileMostPages.
        inline constexpr uint32_t kGrassTileMostPages = kGrassTileMaxRecords / kGrassTilePageRecords;
        static_assert( kGrassTileMaxRecords % kGrassTilePageRecords == 0u, "a tile is whole pages of records" );
        inline constexpr uint64_t kGrassTilePageBytes    = uint64_t{ kGrassTilePageRecords } * kGrassTileRecordBytes;
        inline constexpr uint64_t kGrassTileSegmentBytes = kGrassTilePageBytes * kGrassTileSegmentPages;
        static_assert( kGrassTileSegmentBytes <= UINT32_MAX );
        // @p pages rounded up to whole segments.
        inline constexpr uint32_t SegmentPages( const uint32_t pages )
        {
            return ( pages + kGrassTileSegmentPages - 1u ) / kGrassTileSegmentPages * kGrassTileSegmentPages;
        }

        // CPU-GRASS-POOL-2: tile (x, z)'s cell of a ring grid @p side cells wide (VarietyGpu::TileRings).
        inline uint32_t RingCell( const int32_t x, const int32_t z, const uint32_t side )
        {
            const auto wrap = [side]( const int32_t v )
            {
                const int32_t m = v % static_cast<int32_t>( side );
                return static_cast<uint32_t>( m < 0 ? m + static_cast<int32_t>( side ) : m );
            };
            return wrap( z ) * side + wrap( x );
        }
        // CPU-GRASS-POOL-2: ShaderPush::GrassGenerate::Base of a variety (GrassRenderer::VarietyGpu): its header entry in
        // the shared tile table and its first word of the shared tile feedback; CPU-GRASS-POOL-3: z its first word
        // of the shared tile pool words (GrassRenderer m_TileWordsPool).
        // CPU-GRASS-POOL-7: ShaderPush::GrassGenerate::Ranges of a variety: its params record, its first chunks word and
        // its first segment table entry in the shared pools (GrassRenderer m_ParamsPool / m_ChunksPool /
        // m_SegmentTablesPool).
        template <typename Gpu>
        glm::uvec4 TileRanges( const Gpu& gpu )
        {
            const uint64_t record = static_cast<uint64_t>( gpu.ParamsWords.size() ) * 4u;
            return glm::uvec4( static_cast<uint32_t>( gpu.Params.Offset / record ),
                               static_cast<uint32_t>( gpu.Chunks.Offset / 4u ),
                               static_cast<uint32_t>( gpu.TilePool.Offset / sizeof( uint64_t ) ), 0u );
        }
        template <typename Gpu>
        glm::uvec4 TileBase( const Gpu& gpu )
        {
            return glm::uvec4( gpu.TileTableBase, gpu.FeedbackSlot * kGrassTileFeedbackWords,
                               static_cast<uint32_t>( gpu.TileWords.Offset / 4u ), 0u );
        }
        // GpuInstanceBucket: count, first, capacity, and a mesh level's half screen size (bit pattern; 0 for a blade).
        inline constexpr uint32_t kBucketWords = 4u;
        // GRASS-VIS: CameraArgs' words per bucket after its bucket table (GrassGenerate.shader CameraArgs):
        // candidates appended, candidates frozen, phase 1's drawn, phase 2's appended. GRASS-MEM: the candidates
        // are ONE list a variety (each names its bucket), so the first two words are the variety's and live in
        // bucket 0's (GrassCull.shader CullInstance, FinalizeCamera); the other buckets' pairs stay 0.
        inline constexpr uint32_t kPhaseWords = 4u;
        // GRASS-VIS-7: Feedback's words per variety past its bucket counts (GrassCull.shader FinalizeFull): the
        // written mark, the full list's drawn count, the camera's phase-1 drawn count, phase 2's appended count.
        // GPU-COST-21: then one drawn count per cascade view's list (GrassCull.shader FinalizeCascades).
        // GRASS-STABLE: then the records of the culled tiles dropped past the variety's RowBudget this frame (the
        // far edge, GrassCull.shader kFeedbackDroppedWord). The words are STATS under the variety table's
        // StatsMark - the profiler's drawn counts and the log's dropped rows; nothing is sized or gated by them.
        inline constexpr uint32_t kFeedbackDroppedWord = 4u + kGrassCascadeLists;
        // GRASS-GPU-BASES: then the mesh instances FIRSTS cut past the view's mesh range (GrassMeshSectionRows
        // Rows.w summed over the variety's sections, GrassCull.shader kFeedbackCutWord) - the log's cut, a stat.
        inline constexpr uint32_t kFeedbackCutWord   = kFeedbackDroppedWord + 1u;
        inline constexpr uint32_t kFeedbackTailWords = kFeedbackCutWord + 1u;
        // FPS-GRASS-VIS, THE RASTER'S CENSUS (UE's GPU-culling stats per LOD): past the tail, one word per bucket -
        // the camera's phase-1 drawn instances of it (GrassCull.shader kFeedbackCameraWord), priced in triangles
        // by the bucket's strip level or LOD (BucketTriangles). A variety's feedback is 2 x buckets + the tail.
        inline constexpr uint32_t kFeedbackCameraWord = kFeedbackTailWords;

        // The triangles one instance of bucket @p bucket draws: a blade's strip level (submesh b = bucket b), a
        // mesh's LOD level over every submesh (its base range where it has no chain).
        [[nodiscard]] inline uint64_t BucketTriangles( const std::vector<Submesh>& submeshes, const uint32_t bucket,
                                                const bool blade ) noexcept
        {
            if ( blade )
                return bucket < submeshes.size() ? submeshes[bucket].IndexCount / 3u : 0u;
            uint64_t triangles = 0u;
            for ( const Submesh& sm : submeshes )
                triangles += ( sm.LODs.empty() ? sm.IndexCount
                                               : sm.LODs[std::min<std::size_t>( bucket, sm.LODs.size() - 1u )].IndexCount ) /
                             3u;
            return triangles;
        }
        static_assert(
             kGrassCascadeLists == MeshRenderer::kCascadeViews &&
                  kGrassCascadeLists == GrassDrawCounters::kCascadeViews && kGrassCascadeLists == 8u,
             "GrassCull.shader VarietyCascadePlanes[48] and FinalizeCascades' eight views are sized by it" );
        // A camera candidate's two uvec4 (GrassCull.shader CullInstance): its sphere, and its row of Instances
        // with its bucket. GRASS-MEM (UE Nanite: one candidate buffer a view, never one per list): a variety holds
        // RowBudget of them - a law row is a candidate at most once a frame.
        inline constexpr uint32_t kCandidateBytes = 32u;
        // GPU-COST-22: one slot of the camera's list or a cascade's (GrassGenerate.shader CameraIds / CascadeIds,
        // the vertex stages' GpuInstanceIds): the row of Instances it draws. An instance's mat4 lies in Instances
        // alone.
        inline constexpr uint32_t kGrassIdBytes = sizeof( uint32_t );
        static_assert( kGrassIdBytes == 4u && sizeof( glm::mat4 ) == 64u,
                       "GrassGenerate.shader: uint GrassCameraIdsData[] / GrassCascadeIdsData[], mat4 "
                       "GrassInstancesData[]" );
        // GrassVarietyTableGpu / GrassVarietyRowGpu, THE VARIETY TABLE GrassCull reads: GrassLayout.hpp.
        // GrassVarietyRows.glslh kGrassRowBlade: a blade strip's records, sets of one record per bucket.
        inline constexpr uint32_t kRowBlade = 1u;
        // GrassVarietyRows.glslh kGrassRowCascadesHeld: the row's cascade lists hold from an earlier frame
        // (VarietyGpu::CascadeKey), GrassCull neither culls nor finalizes them.
        inline constexpr uint32_t kRowCascadesHeld = 2u;
        // GrassVarietyRows.glslh kGrassRowCameraHeld: with its cascades, the row's camera list and candidates hold
        // from an earlier frame (VarietyGpu::CameraKey); GrassCull gives the row no camera cull groups.
        inline constexpr uint32_t kRowCameraHeld = 4u;
        // GrassVarietyRows.glslh kGrassChunkHeader / kGrassChunkWords (the chunk contract): Chunks' header (x = the
        // chunks, one per tile slot and cluster, y = the records dropped for want of room, z = the room, w = the layout's
        // generation; GrassCull writes y and w) and the words of one chunk. A tile build or free is a new
        // VarietyGpu::Generation (TileVersion -> FrameKey), so the held cascade lists never see a reused row.
        inline constexpr uint32_t kChunkHeaderWords = 4u;
        // GRASS-CULL-COST-3: words 10..25 are the camera cull's law words (the generation, the kept box, the codes,
        // the first slot of Instances).
        inline constexpr uint32_t kChunkWords = 26u;
        // GrassVarietyRows.glslh kGrassTileNodeWords (FPS-GRASS-CULL-GPU2, the tiles' nodes): past the chunks'
        // room, per tile slot the union of its chunks' root boxes and their largest scale (0 in a fresh buffer:
        // empty).
        inline constexpr uint32_t kTileNodeWords = 7u;
        // GrassVarietyRows.glslh kGrassLawBuckets: a chunk's law words keep each record's bucket + 1 in four bits.
        inline constexpr uint32_t kLawBuckets = 15u;
        // GrassCull's dispatch buffer (GrassCull.shader CullDispatch, a buffer of this frame's graph): the camera
        // cull's, phase 2's and the held setup's VkDispatchIndirectCommand, each on a uvec4 (w: its groups), then
        // per culled row a uvec4 of its first groups. The CPU never reads it.
        inline constexpr uint32_t kCullDispatchHeader      = 3u;
        inline constexpr uint64_t kPostDispatchOffset      = sizeof( glm::uvec4 );
        inline constexpr uint64_t kHeldSetupDispatchOffset = 2u * sizeof( glm::uvec4 );
        // GrassCull.shader's modes (Hzb.w).
        // 0, the dispatch, has no pass of its own (FPS-GRASS-CULL-COST): CommitFrame uploads it.
        inline constexpr uint32_t kCullModeCameraCull     = 1u;
        // GRASS-GPU-BASES (UE 5 InstanceCulling: count, prefix, write): mode 1 counts the buckets and its last
        // group lays the firsts out (FIRSTS); mode 8 appends the counted records at those firsts and lays the mesh
        // sections' rows out (its last group).
        inline constexpr uint32_t kCullModeCameraAppend = 8u;
        // 2, the camera cull's finalize, has no pass of its own (FPS-GRASS-CULL-COST): mode 1's last group runs it.
        inline constexpr uint32_t kCullModePostOcclusion = 3u;
        inline constexpr uint32_t kCullModePostFinalize  = 4u;
        // 5, the camera cull's instances, has no pass of its own (FPS-GRASS-CULL-2): mode 1's subgroups cull their
        // met chunks' records.
        inline constexpr uint32_t kCullModeCameraTiles = 6u;
        // FPS-GRASS-SETUP-FUSE: the held camera lists' setup records (a thread per drawn slot of a held row).
        inline constexpr uint32_t kCullModeHeldSetup = 7u;
        // GrassCull.shader GrassCullSetupRow Kind.x: what a row's camera slots' setup records are.
        inline constexpr uint32_t kCullSetupNone  = 0u;
        inline constexpr uint32_t kCullSetupBlade = 1u;
        inline constexpr uint32_t kCullSetupMesh  = 2u;
        // The tiles' list's room (GrassCull.shader Rows.y, a push word): every culled row's tile slots, capped so the
        // list's buffer stays bounded by what a frame can name.
        inline constexpr uint64_t kTileRoomLimit = uint64_t( 1u ) << 26u;
        // FPS-GRASS-CULL-GPU2, the tiles' list (GrassCull.shader CullTiles, a buffer of this frame's graph): the
        // chunk pass's VkDispatchIndirectCommand and the tiles appended on a uvec4, then a uvec2 (row, slot) per
        // tile the tile pass let through, room for every culled row's tile slots. The CPU never reads it.
        inline constexpr uint64_t kTileHeaderBytes = sizeof( glm::uvec4 );
        inline constexpr uint64_t kTileEntryBytes  = sizeof( glm::uvec2 );

        // GRASS-CULL-HIER-1, THE CASCADES' GUARD BAND (UE's cached shadow views keep their culled casters while the
        // view's cached region still covers the moved view): a camera that only turns carries each cascade's box -
        // fitted to its slice of the view - about the camera; a turn of kCascadeGuardTurn moves the slice's centre
        // by the chord 2 d sin( turn / 2 ) of its distance d from the camera. d is measured across the light, from
        // the box's centre - which is the slice's across the light, while along it a caster box reaches toward the
        // light past its slice - so a view along the light grows the box less and re-grows it sooner. GrassCull
        // culls a list against its box grown by that chord on every side (ViewVolumes::CascadePlanes), and the grown
        // box stays while each later box lies inside it, so a turning camera re-culls a cascade once per
        // kCascadeGuardTurn of turn, not on every texel the cascade scrolls. What the grown box adds past the
        // cascade's own falls outside its map: the rasterizer drops it, the picture does not change.
        inline constexpr float kCascadeGuardTurn = 0.5235988f; // 30 degrees, rad
        // Frustum.hpp's planes in opposite pairs: near / far, left / right, up / down.
        inline constexpr uint32_t kBoxPlanePairs[3][2] = { { Core::PLANE_NEAR, Core::PLANE_FAR },
                                                    { Core::PLANE_LEFT, Core::PLANE_RIGHT },
                                                    { Core::PLANE_UP, Core::PLANE_DOWN } };

        // The eight corners of the box six planes bound (xyz.n + w >= 0 inside, Frustum.hpp's order), each where one
        // plane of every pair meets; false for a box whose planes do not meet in a point (an unbuilt one).
        inline bool BoxCorners( const glm::vec4 ( &planes )[6], glm::vec3 ( &corners )[8] )
        {
            for ( uint32_t corner = 0; corner < 8u; ++corner )
            {
                const glm::vec4& a   = planes[kBoxPlanePairs[0][corner & 1u]];
                const glm::vec4& b   = planes[kBoxPlanePairs[1][( corner >> 1u ) & 1u]];
                const glm::vec4& c   = planes[kBoxPlanePairs[2][( corner >> 2u ) & 1u]];
                const glm::vec3  bc  = glm::cross( glm::vec3( b ), glm::vec3( c ) );
                const glm::vec3  ca  = glm::cross( glm::vec3( c ), glm::vec3( a ) );
                const glm::vec3  ab  = glm::cross( glm::vec3( a ), glm::vec3( b ) );
                const float      det = glm::dot( glm::vec3( a ), bc );
                if ( !( std::abs( det ) > 0.0f ) )
                    return false;
                corners[corner] = -( a.w * bc + b.w * ca + c.w * ab ) / det;
            }
            return true;
        }

        // Whether the box @p planes bound lies inside the box @p guard bounds (every corner on the inner side of
        // every guard plane).
        inline bool BoxInsideGuard( const glm::vec4 ( &planes )[6], const glm::vec4 ( &guard )[6] )
        {
            glm::vec3 corners[8];
            if ( !BoxCorners( planes, corners ) )
                return false;
            for ( const glm::vec3& corner : corners )
            {
                for ( const glm::vec4& plane : guard )
                {
                    if ( glm::dot( glm::vec3( plane ), corner ) + plane.w < 0.0f )
                        return false;
                }
            }
            return true;
        }

        // The guard box of the cascade box @p planes for a camera at @p camera: each plane pushed out by the chord
        // a kCascadeGuardTurn turn moves the box across the light (the near plane's normal). A box without corners
        // is its own.
        inline void GuardBox( const glm::vec4 ( &planes )[6], const glm::vec3& camera, glm::vec4 ( &guard )[6] )
        {
            std::copy( std::begin( planes ), std::end( planes ), std::begin( guard ) );
            glm::vec3 corners[8];
            if ( !BoxCorners( planes, corners ) )
                return;
            glm::vec3 centre( 0.0f );
            for ( const glm::vec3& corner : corners )
                centre += corner * 0.125f;
            const glm::vec3 light  = glm::normalize( glm::vec3( planes[Core::PLANE_NEAR] ) );
            const glm::vec3 offset = centre - camera;
            const glm::vec3 across = offset - light * glm::dot( offset, light );
            const float     chord  = 2.0f * glm::length( across ) * std::sin( 0.5f * kCascadeGuardTurn );
            for ( glm::vec4& plane : guard )
                plane.w += chord * glm::length( glm::vec3( plane ) );
        }

        // Instances whose cell centre lies within [inner, outer) of the camera, the ring widened on each side by
        // one jittered cell and by @p moved, the farthest a blade's scatter and clump pull carry it from its cell.
        inline uint32_t RingCapacity( double inner, double outer, double cell, double moved )
        {
            const double lo = std::max( 0.0, inner - 1.5 * cell - moved );
            const double hi = outer + 1.5 * cell + moved;
            return static_cast<uint32_t>( std::ceil( 3.14159265 * ( hi * hi - lo * lo ) / ( cell * cell ) ) );
        }
        // UE FGrassBuilderBase: SqrtMaxInstances = sqrt(Extent^2 * GrassDensity / 1000 / 1000), i.e. one instance
        // per (1e6 / Density) cm^2 - the grid cell's side.
        inline float CellSizeCm( const GrassPlacement& placement )
        {
            return std::sqrt( 1.0e6f / placement.Density );
        }

        // The variety's placement under the view's Foliage quality (UE: grass.DensityScale x GrassDensity before
        // FGrassBuilderBase sizes its grid, grass.CullDistanceScale x the Start / End cull distances): fewer, larger
        // cells. The one place the distance law's two scales become centimetres (GRASS-AA-FINISH D1,
        // GrassDistanceLaw.hpp GrassReach): the reach (EndCullDistance) x CullDistanceScale, the dense radius
        // (StartCullDistance) x CullDistanceScale x DenseShare - a frame whose rows do not pay for the asked dense
        // radius thins from nearer the eye and still stands out to its reach (GrassRenderer::AssignRowBudgets).
        inline GrassPlacement ScaledPlacement( const GrassPlacement& authored, const GrassQuality& quality )
        {
            GrassPlacement placement = authored;
            placement.Density *= quality.DensityScale;
            placement.StartCullDistance *= quality.CullDistanceScale * quality.DenseShare;
            placement.EndCullDistance *= quality.CullDistanceScale;
            return placement;
        }

        // The farthest a blade's scatter and clump pull carry it from its cell @p cell cm wide (a mesh stays in
        // its cell): the nearest clump point lies within the 3x3 clump cells around the blade, at most 2 * sqrt(2)
        // cells off, and scatter carries the blade up to 2 * Scatter grid cells before that.
        inline double ScatterReach( const GrassVarietyDraw& variety, const double cell )
        {
            if ( !variety.Blade )
                return 0.0;
            return 2.0 * 1.41421356 * variety.Blade->ClumpSize * variety.Blade->ClumpPull +
                   2.0 * variety.Blade->Scatter * cell;
        }
        // The farthest an instance is jittered from its cell's centre, in cells (GrassGenerate's p.Cull.w).
        inline float PlacementJitterCells( const GrassPlacement& placement )
        {
            return std::clamp( placement.PlacementJitter, 0.0f, 0.99f ) * 0.5f;
        }
        // How far an instance can lie outside its cell @p cell cm wide: its jitter, a blade's scatter and clump
        // pull - the band past the radius a variety's tiles are kept for (GrassTileLevels.hpp GrassTileLevelSpan).
        inline float TileStrayCm( const GrassVarietyDraw& variety, const GrassPlacement& placement,
                                  const float cell )
        {
            return static_cast<float>( static_cast<double>( PlacementJitterCells( placement ) * cell ) +
                                       ScatterReach( variety, cell ) );
        }

        // GRASS-STABLE, THE VIEW'S ROW BUDGET (UE r.Nanite.MaxVisibleClusters: a fixed capacity per view, never
        // sized by a read-back; LandscapeGrass grass.MaxInstancesPerComponent): the rows of Instances (one mat4
        // each) every variety one view draws shares, a function of the Foliage tier alone. The instances a field
        // holds scale with the tier's cells per area and the disc's area - DensityScale x CullDistanceScale^2 - so
        // the one source is the rows at the authored quality: High (80 %, 100 %) holds 4 194 304 rows (256 MB),
        // Medium (60 %, 75 %) 1 769 472, Low (30 %, 50 %) 393 216, Cinematic (100 %, 150 %) 11 796 480. Rounded
        // to the nearest whole grain (the percentages arrive as floats: 0.8f is not 0.8) so a tier's budget is one
        // stable number, at least one grain. GrassCull drops the culled tiles past it, farthest first (the far
        // edge), and counts them (kFeedbackDroppedWord).
        inline constexpr uint64_t kGrassRowsAtAuthoredQuality = 5'242'880u;
        inline constexpr uint64_t kGrassRowBudgetGrain        = 65'536u;
        inline uint32_t           ViewRowBudget( const GrassQuality& quality )
        {
            const double scale = std::max( 0.0, static_cast<double>( quality.DensityScale ) ) *
                                 static_cast<double>( quality.CullDistanceScale ) *
                                 static_cast<double>( quality.CullDistanceScale );
            const auto grains = std::max<uint64_t>(
                 1u,
                 static_cast<uint64_t>( std::llround( static_cast<double>( kGrassRowsAtAuthoredQuality ) * scale /
                                                      static_cast<double>( kGrassRowBudgetGrain ) ) ) );
            // A storage buffer's 4 GB of mat4 rows bounds any tier.
            return static_cast<uint32_t>( std::min<uint64_t>( grains * kGrassRowBudgetGrain,
                                                              uint64_t{ UINT32_MAX } / sizeof( glm::mat4 ) ) );
        }
        static_assert( kGrassRowsAtAuthoredQuality * 4u / 5u == 4'194'304u, "High holds 4 194 304 rows" );

        // MEM-BUDGET2 D10, THE TILE POOLS' CEILING (UE grass.MaxInstancesPerComponent x the components a view
        // holds: a count of the content at the Foliage tier, never a share of the card): the records every
        // variety's tile pool together may hold, by Foliage tier, keyed by the tier's view rows (ViewRowBudget's
        // four tiers). Low holds the 64 segments' worth it builds (measured, 4 194 304 records); Medium, High and
        // Cinematic the 238 segments' worth High sat on (15 597 568 records), the ceiling every tier above Low had -
        // no measurement sets Medium or Cinematic apart from it. A quality between the tiers takes the next
        // tier's. The pools hold it whatever the video memory grants: they declare it as both their minimum and
        // their desired bytes (GrassRenderer::m_TilePoolBudget, GpuMemoryBudget), and its grant never caps them
        // (GRASS-TAA-ZERO D9: a live grant made two plays of one scene differ).
        struct GrassTilePoolTier
        {
            uint64_t ViewRows; // ViewRowBudget at the tier
            uint64_t Records;  // the tile pools' ceiling there
        };
        inline constexpr uint64_t kGrassSegmentRecords = uint64_t{ kGrassTileSegmentPages } * kGrassTilePageRecords;
        inline constexpr std::array<GrassTilePoolTier, 4> kGrassTilePoolCeilings{ {
             { kGrassRowsAtAuthoredQuality * 3u / 10u / 4u, 64u * kGrassSegmentRecords },        // Low (30 %, 50 %)
             { kGrassRowsAtAuthoredQuality * 6u / 10u * 9u / 16u, 238u * kGrassSegmentRecords }, // Medium (60 %, 75 %)
             { kGrassRowsAtAuthoredQuality * 4u / 5u, 238u * kGrassSegmentRecords },            // High (80 %, 100 %)
             { kGrassRowsAtAuthoredQuality * 9u / 4u, 238u * kGrassSegmentRecords } } }; // Cinematic
        static_assert( kGrassTilePoolCeilings[0].ViewRows == 393'216u &&
                            kGrassTilePoolCeilings[1].ViewRows == 1'769'472u &&
                            kGrassTilePoolCeilings[3].ViewRows == 11'796'480u,
                       "the tiers' rows are ViewRowBudget's" );
        static_assert( kGrassTilePoolCeilings[2].Records == 15'597'568u &&
                            kGrassTilePoolCeilings[0].Records == 4'194'304u,
                       "High: 238 segments of records, Low: 64" );
        inline uint64_t TilePoolCeilingRecords( const GrassQuality& quality )
        {
            const uint64_t rows = ViewRowBudget( quality );
            for ( const GrassTilePoolTier& tier : kGrassTilePoolCeilings )
                if ( rows <= tier.ViewRows )
                    return tier.Records;
            return kGrassTilePoolCeilings.back().Records;
        }

        // GRASS-AA-FINISH-A-FIX1 / GRASS-REACH-SLOTS, THE TILE SLOTS' BUDGET (Ghost of Tsushima / UE: the grass
        // holds a fixed memory budget, and the reach is what it pays for). A variety's tile pool keeps a slot for
        // every resident tile of any level (GrassRenderer::UpdateTiles) and holds as many as GrassTileLevelSlots
        // counts (GrassTileLevels.hpp); a slot costs its most pages' words and its header (GrassTileWords), its
        // clusters' chunks and its node (GrassChunks) and its share of the segment table (8 bytes a segment of
        // kGrassTileSegmentPages pages, rounded up to a byte): 2397 bytes, whatever its level. A variety's pools
        // round up by at most a segment's words, the words' and the chunks' header and a table word, and each of
        // its three ranges by the pools' 256-byte alignment (GrassBufferPools kPoolAlignment). The slots grow with
        // the density times the dense radius squared and the logarithm of the reach, as the rows do, so their
        // bytes are a fixed share of the view's rows: 128 bytes a row, High's 4 194 304 rows -> 512 MB of
        // GrassChunks, GrassTileWords and GrassTileSegments. Without a ceiling the asked reach through
        // FIELD_Barn's 70-degree lens made 1.41 GB of chunks and 0.59 GB of words with tiles of one level and ran
        // the device out of memory (scn-1210-144337). The slots are paid after the rows, at the reach the rows
        // paid for, the dense radius shortened first (AssignRowBudgets, GrassDistanceLaw.hpp
        // GrassReachForSlotBudget).
        inline constexpr uint64_t kGrassTileSlotBytes =
             uint64_t{ kGrassTileMostPages + kGrassTileHeaderWords + kGrassTileClusters * kChunkWords +
                       kTileNodeWords } *
                  4u +
             ( sizeof( uint64_t ) * kGrassTileMostPages + kGrassTileSegmentPages - 1u ) / kGrassTileSegmentPages;
        static_assert( kGrassTileSlotBytes == 2397u,
                       "a slot: 16 page words, 160 header words, 16 chunks of 26 words, "
                       "a node of 7, a byte of segment table" );
        inline constexpr uint64_t kGrassTileVarietyBytes =
             uint64_t{ 1u + kGrassTileSegmentPages + kChunkHeaderWords } * 4u + sizeof( uint64_t ) + 3u * 256u;
        inline constexpr uint64_t kGrassTileSlotBytesPerViewRow = 128u;
        static_assert( kGrassTilePoolCeilings[2].ViewRows * kGrassTileSlotBytesPerViewRow == uint64_t{ 512u }
                                                                                                  << 20u,
                       "High's tile slots hold 512 MB" );
        // The slots @p varieties varieties' tile pools may hold together at @p quality (the paid one,
        // RowBudgetQuality): ViewRowBudget x kGrassTileSlotBytesPerViewRow bytes.
        inline uint64_t ViewTileSlotBudget( const GrassQuality& quality, const std::size_t varieties )
        {
            const uint64_t bytes = uint64_t{ ViewRowBudget( quality ) } * kGrassTileSlotBytesPerViewRow;
            const uint64_t fixed = uint64_t{ varieties } * kGrassTileVarietyBytes;
            return bytes > fixed ? ( bytes - fixed ) / kGrassTileSlotBytes : 0u;
        }

        // GRASS-MEM, THE VIEW'S TRACED ROWS (UE r.RayTracing.Culling.Radius, RayTracingInstanceCulling: the
        // instances that enter the TLAS are culled by a ray-tracing radius of its own and the TLAS is sized by
        // the ones that pass - never by the raster's capacity, as Nanite's MaxVisibleClusters is raster-only): the
        // TLAS rows every variety one view traces shares, the same at every Foliage tier (the radius is the ray
        // tracer's, not the field's). A TLAS row costs 64 bytes of instance buffer and about 183 of the
        // structure (measured: 1532.6 MB for 8 388 608 rows), and both round the view's rows up to a power of two
        // (VulkanRayTracingScene), so 524 288 traced rows beside up to as many CPU rows are 1 048 576 rows:
        // 64 MB + 191.6 MB, where the raster's 4 194 304 rows at High made 8 388 608 (512 MB + 1532.6 MB).
        inline constexpr uint32_t kGrassTraceRowBudget = 524'288u;
        // THE NEAR DISC EVERY VARIETY TRACES: the traced disc is about the field eye (the centre of the camera's
        // tile, FieldEye), which the camera stands up to half a tile's diagonal from, so a variety's traced rows
        // first cover the disc that reaches kGrassTraceNearCells cells past the camera wherever it stands in the
        // tile (VarietyTraceNearRows) - a sparse variety's small share of the budget alone left the camera
        // outside its disc. The rest of the budget is shared after them (GrassRenderer::AssignRowBudgets).
        inline constexpr uint32_t kGrassTraceNearCells = kGrassTileCells / 2u;
        // The ray-tracing cull radius of a variety (cm, about the field eye, in the ground plane as RingCapacity
        // counts): the largest whose disc holds at most @p traceRows records - RingCapacity( 0, radius ) x
        // @p rowsPerCell <= traceRows, inverted - so every record GrassCull keeps inside it has a TLAS row and the
        // cut is the radius alone, never the order the lists were appended in. 0: no cell fits. A variety whose
        // traced rows are its whole @p rowBudget traces every record of its list: no radius.
        inline float TraceRadius( const uint32_t traceRows, const uint32_t rowBudget, const uint32_t rowsPerCell,
                                  const double cell, const double moved )
        {
            if ( traceRows >= rowBudget )
                return std::numeric_limits<float>::max();
            const double cells = static_cast<double>( traceRows / std::max( rowsPerCell, 1u ) );
            return static_cast<float>(
                 std::max( 0.0, cell * std::sqrt( cells / 3.14159265 ) - 1.5 * cell - moved ) );
        }

        // A variety's weight in the view's row budget: the instances its whole disc can hold under the Foliage
        // tier at the authored lens (every cell within EndCullDistance kept, RingCapacity) - what the generator
        // could keep, never what it kept last frame, so a variety's share depends on the tier and the plan's set
        // of varieties alone (a zooming lens does not move it). 0: the variety places nothing.
        inline uint32_t VarietyRowWeight( const GrassVarietyDraw& variety, const GrassQuality& quality )
        {
            const GrassPlacement p = ScaledPlacement( variety.Placement, quality );
            if ( !( p.Density > 0.0f ) || !( p.EndCullDistance > 0.0f ) )
                return 0u;
            const double cell = CellSizeCm( p );
            return RingCapacity( 0.0, p.EndCullDistance, cell, ScatterReach( variety, cell ) );
        }
        // GRASS-MEM: the records of a variety's near traced disc (kGrassTraceNearCells): the disc about the field
        // eye of half a tile's diagonal + kGrassTraceNearCells cells, a mesh's counted twice (a record of a mesh
        // with levels may sit in two buckets, its fade twin) - TraceRadius of them is at least that radius.
        inline uint32_t VarietyTraceNearRows( const GrassVarietyDraw& variety, const GrassQuality& quality )
        {
            const GrassPlacement p = ScaledPlacement( variety.Placement, quality );
            if ( !( p.Density > 0.0f ) || !( p.EndCullDistance > 0.0f ) )
                return 0u;
            const double cell = CellSizeCm( p );
            const double reach = cell * ( kGrassTileCells * 0.70710678 + kGrassTraceNearCells );
            return ( variety.Blade ? 1u : 2u ) * RingCapacity( 0.0, reach, cell, ScatterReach( variety, cell ) );
        }

        // The view's four side planes (Gribb-Hartmann on the unjittered ViewProjection), normalised; the near and
        // far planes are left to the cull distance, so the depth convention does not matter.
        inline void SidePlanes( const glm::mat4& viewProjection, glm::vec4 ( &planes )[4] )
        {
            const glm::vec4 row0( viewProjection[0][0], viewProjection[1][0], viewProjection[2][0],
                                  viewProjection[3][0] );
            const glm::vec4 row1( viewProjection[0][1], viewProjection[1][1], viewProjection[2][1],
                                  viewProjection[3][1] );
            const glm::vec4 row3( viewProjection[0][3], viewProjection[1][3], viewProjection[2][3],
                                  viewProjection[3][3] );
            const glm::vec4 raw[4] = { row3 + row0, row3 - row0, row3 + row1, row3 - row1 };
            for ( int i = 0; i < 4; ++i )
                planes[i] = raw[i] / glm::length( glm::vec3( raw[i] ) );
        }

        // GRASS-CULL-UNIFY-1, THE FIELD EYE (UE: a landscape component's grass is built once and kept while the
        // component is within the cull distance - it does not follow the view): the camera snapped to the centre
        // of the tile grid's cell it stands in (@p side = one tile, cm), on all three axes. The tile cull's
        // distances, thinning and levels are measured from it, so its instances change only when it steps into the
        // next cell - the frame the resident tiles change (UpdateTiles is given the same eye) - never on a turn.
        // CSM-SCROLL-3: a cascade thins its blades from it too (GpuInstanceBladeShadowLod::ThinOrigin), so a cached
        // cascade's static layer holds while the eye stays in a tile and scrolls.
        inline glm::vec3 FieldEye( const glm::vec3& camera, const float side )
        {
            return ( glm::floor( camera / side ) + 0.5f ) * side;
        }

        // LOD-DITHER-GRASS-SIDE: whether every section of a mesh variety clips per pixel (Masked) - the cells that
        // clip the dithered LOD transition (Mesh/Surface/SurfaceTypes.glslh DESERT_SURFACE_LOD_CLIPPED; the mesh
        // renderer's clipsDitheredLod rule). Only then may the law draw a fading instance at both levels; an opaque
        // section would draw both whole, so its variety switches at once (UE: an opaque mesh without
        // DitheredLODTransition pops).
        inline bool SectionsClipDitheredLod( const GrassVarietyDraw& variety ) noexcept
        {
            if ( variety.Sections.empty() )
                return false;
            for ( const GrassSectionDraw& section : variety.Sections )
            {
                const auto* const material =
                     section.Material
                          ? dynamic_cast<const DataDrivenMaterial*>( section.Material->GetParentMaterial() )
                          : nullptr;
                if ( material == nullptr || material->GetSchema().Blend != Core::Formats::SurfaceBlendMode::Masked )
                    return false;
            }
            return true;
        }

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct GrassGenerateShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, Field );
            DESERT_SHADER_PARAMETER( StorageBuffer, Params );
            DESERT_SHADER_PARAMETER( StorageBuffer, TilePool );
            DESERT_SHADER_PARAMETER( StorageBuffer, TileWords );
            DESERT_SHADER_PARAMETER( StorageBuffer, Tiles );
            DESERT_SHADER_PARAMETER( StorageBuffer, TileFeedback );
            DESERT_SHADER_PARAMETER( StorageBuffer, Chunks );
        };

        // RENDER-JOB-CPU-4: Programs/Grass/GrassDrawCompact.shader's slots and push block (std430).
        struct GrassDrawCompactShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, CompactTable );
            DESERT_SHADER_PARAMETER( StorageBuffer, CompactCommands );
            DESERT_SHADER_PARAMETER( StorageBuffer, CompactDrawRows );
            DESERT_SHADER_PARAMETER( StorageBuffer, CompactCounts );
        };
        // The bins' table: at least kDrawBinMinSlots, at most kDrawBinMaxEntries (the gather's dispatch y, a row
        // per entry; a table holds no more slots than its entries can name). A frame a section did not fit
        // doubles it up to that bound (GpuDrawBinFrame::Overflow).
        inline constexpr uint32_t kDrawBinMinSlots   = 1024u;
        inline constexpr uint32_t kDrawBinMaxEntries = 65535u;

        inline uint64_t BufferAddress( const std::shared_ptr<ShaderResources::StorageBuffer>& buffer )
        {
            if ( buffer == nullptr )
                return 0u;
            const Common::ResultStr<uint64_t> address = buffer->GetDeviceAddress();
            if ( !address )
                return 0u;
            return address.GetValue();
        }

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct GrassCullShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, Varieties );
            DESERT_SHADER_PARAMETER( StorageBuffer, CullDispatch );
            DESERT_SHADER_PARAMETER( StorageBuffer, CullTiles );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, GrassHzbTexture );
            // FPS-GRASS-SETUP-FUSE: what the appending thread writes a slot's setup record from, and the records.
            DESERT_SHADER_PARAMETER( UniformBuffer, CameraUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, CullSetupRows );
            DESERT_SHADER_PARAMETER( StorageBuffer, CullSetupRecords );
            DESERT_SHADER_PARAMETER( Texture, DeformHeight0 );
            DESERT_SHADER_PARAMETER( Texture, DeformHeight1 );
            DESERT_SHADER_PARAMETER( Texture, DeformDetail0 );
            DESERT_SHADER_PARAMETER( Texture, DeformDetail1 );
            DESERT_SHADER_PARAMETER( StorageBuffer, DeformationParams );
            DESERT_SHADER_PARAMETER( Sampler, DeformationFieldSampler );
        };

        inline constexpr uint64_t kBladeSetupRecordBytes = 64u; // GrassBlade.glslh GrassBladeSetupData
        // The setup buffer's records of the view's law rows (one a row of @p viewRowBytes, at least one): the mesh
        // sections' GrassMeshSectionRows records follow them (PrepareVariety reserves, CommitBladeSetup sizes).
        inline uint64_t SetupViewRecords( const uint64_t viewRowBytes )
        {
            return std::max<uint64_t>( viewRowBytes / kBladeSetupRecordBytes, 1u );
        }

        // FPS-GRASS-BLADE-SETUP, ONE MESH SETUP A VARIETY (UE 5 Nanite: instance data is per instance, never per
        // material bin): a mesh variety's setup record - the instance's wind sway now and before, its LOD level -
        // is the same for every section (the sections share the camera list, its bucket firsts and the level
        // records; the sway reads only the instance's origin and the wind). It is set up once, with the
        // FIRST TABLED section's levels and submeshes (the cull row's Visibility; GRASS-GPU-BASES: the bucket
        // firsts are the GPU's, FIRSTS), at the variety's own record (GRASS-MEM: VarietyGpu::SetupFirst + its law row of the view's
        // setup records - one record an instance, never a section's raster-stream rows), and every section's
        // resolve reads it there (Slots.z: that record in the bound setup buffer, FPS-GRASS-MESH-SETUP-5). Was:
        // one setup row per section, each writing the same record into its own rows - the mesh setup's threads and
        // writes times the section count. The section count when none is tabled.
        inline size_t MeshSetupSection( const std::vector<uint8_t>& tabled )
        {
            for ( size_t s = 0u; s < tabled.size(); ++s )
                if ( tabled[s] != 0u )
                    return s;
            return tabled.size();
        }

        // A pass over the variety table that runs ONE group (GrassCull's post finalize mode): its one binding
        // block, @p push, one dispatch.
        inline Common::BoolResultStr DispatchOneGroup( RDG::PassContext& context, const ComputePipeline& pipeline,
                                                const ShaderPush::GrassCull& push )
        {
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::DispatchCompute( bindings, pipeline, 1, 1, 1 );
        }

        // WHAT A VARIETY ASKS OF ITS TEXTURES (TEX-STREAMING). UE streams a grass HISM's textures like any
        // primitive's: the distance from the view to the component's bounds, the mesh's size at that distance
        // (FRenderAssetInstanceView). The instances live only on the GPU here, so the nearest one is taken where
        // it can grow: the field's ground nearest the camera (its sample under the eye, the eye clamped onto the
        // field), out to the variety's EndCullDistance through this lens. Without it every grass texture kept the
        // tail it was loaded with (mip 4 of a 2K atlas) at the camera's feet: a near patch of thin grey stalks.
        inline void NoteVarietyTextureDemand( const GrassVarietyDraw& variety, const Desert::Mesh& mesh,
                                       const GrassFieldData& field, const ViewFrame& frame,
                                       const float endCullDistance, const float mipBias )
        {
            const std::vector<uint32_t>& w          = field.Words;
            const uint32_t               viewHeight = frame.Split.Output.Height;
            if ( w.size() < 8 || w[0] == 0 || w[1] == 0 || viewHeight == 0 )
                return;
            const glm::vec3 eye     = frame.CameraPosition;
            const glm::vec2 origin  = { std::bit_cast<float>( w[4] ), std::bit_cast<float>( w[5] ) };
            const float     spacing = std::bit_cast<float>( w[6] );
            if ( !( spacing > 0.0f ) || w.size() < 8ull + static_cast<uint64_t>( w[0] ) * w[1] )
                return;
            const auto sampleOf = [&]( const float at, const float from, const uint32_t count )
            {
                const float i = std::round( ( at - from ) / spacing );
                return static_cast<uint32_t>( std::clamp( i, 0.0f, static_cast<float>( count - 1 ) ) );
            };
            const uint32_t sx     = sampleOf( eye.x, origin.x, w[0] );
            const uint32_t sz     = sampleOf( eye.z, origin.y, w[1] );
            const float    height = std::bit_cast<float>( w[8 + static_cast<size_t>( sz ) * w[0] + sx] );
            // No tile loaded under the nearest sample: the ground is not known, so the eye's own height stands for
            // it (the nearest an instance can be is then the camera itself - all the mips, never too few).
            const glm::vec3         ground = { origin.x + static_cast<float>( sx ) * spacing,
                                       height == kGrassNoHeight ? eye.y : height,
                                               origin.y + static_cast<float>( sz ) * spacing };
            const Geometry::LODView view{ eye, frame.Projection };
            if ( glm::length( ground - eye ) > endCullDistance * DrawDistanceScale( view ) )
                return;
            const GrassPlacement& p        = variety.Placement;
            const float           maxScale = std::max( { p.ScaleX.y, p.ScaleY.y, p.ScaleZ.y, 1.0e-3f } );
            float                 radius   = 0.0f;
            if ( variety.Blade )
                radius = 0.5f * variety.Blade->Height;
            else
            {
                const Common::Math::AABB bounds = Geometry::LocalBounds( mesh.GetSubmeshes() );
                radius                          = 0.5f * glm::length( bounds.Max - bounds.Min );
            }
            const float pixels = TextureStreamingDemand::BiasedPixels(
                 TextureStreamingDemand::ScreenPixels( ground + glm::vec3( 0.0f, radius, 0.0f ), radius * maxScale,
                                                       view, viewHeight ),
                 mipBias );
            for ( const GrassSectionDraw& section : variety.Sections )
                if ( section.Material )
                    TextureStreamingDemand::Get().Note( section.Material->GetParentMaterial(), pixels );
        }

    } // namespace GrassDetail

    // RENDER-PARALLEL-SETUP: one variety's frame between its three steps (GrassRenderer.hpp, PrepareVariety).
    struct GrassRenderer::VarietyPlan
    {
        // PrepareVariety's, serial: what the plan reads of the variety, its entry and the view.
        const GrassVarietyDraw* Variety   = nullptr;
        Desert::Mesh*           MeshAsset = nullptr; // only GetSubmeshes is read on the task
        VarietyGpu*             Gpu       = nullptr;
        const ViewFrame*        Frame     = nullptr;
        const ViewVolumes*      Volumes   = nullptr;
        const MeshRenderer*     Meshes    = nullptr;
        GrassPlacement          Placement{};
        GrassFieldLens          FieldLens{};
        float                   Cell = 0.0f, Lens = 0.0f, Radius = 0.0f, KeepShare = 0.0f, LodDistance = 0.0f;
        float                   FarLodDistance = 0.0f, BoundsRadius = 0.0f, BoundsHeight = 0.0f, SnowDepth = 0.0f;
        float                   SmallDistance = 0.0f; // a blade's small bucket's start (GrassCull p.Lod.w)
        uint32_t                Buckets = 0u, Records = 0u;
        uint64_t                FieldRevision = 0u;
        // GRASS-STABLE, PrepareFrame's (render thread, before PrepareVariety): the variety's fixed share of the
        // view's row budget - ViewRowBudget x its VarietyRowWeight over the plan's (VarietyGpu::RowBudget) - and
        // where it starts in the view's one range of rows (the prefix of the shares before it).
        uint32_t RowBudget = 0u;
        uint32_t RowBase   = 0u;
        // GRASS-MEM, PrepareFrame's too: the variety's rows of the view's traced rows (kGrassTraceRowBudget) -
        // its near disc's first, then its share of the rest (AssignRowBudgets); at most RowBudget.
        uint32_t TraceRows = 0u;
        // PlanVariety's, on a task: the params and the tile build's inputs (UpdateTiles).
        GrassParamsGpu        Params{};
        std::vector<uint32_t> TilePlacement;
        std::vector<uint32_t> TileThin;
        glm::vec3             Eye{ 0.0f };
        // LOD-DITHER-GRASS-SIDE: the law's two LOD eyes (VarietyGpu::LodEyes).
        glm::vec4             LodEyes[2]{ glm::vec4( 0.0f ), glm::vec4( 0.0f ) };
        float                 Stray = 0.0f;
        // FPS-GRASS-PLAN: ReadVarietyFeedback's, render thread, before PrepareVariety: the entry's feedback words
        // (its Buckets at the read, then the tail) and whether they were read; the field (an index of m_Queue)
        // and whether PrepareVariety kept the variety (PlanFrame plans and CommitFrame applies only those).
        std::array<uint32_t, 2u * GrassDetail::kLawBuckets + GrassDetail::kFeedbackTailWords> Counted{};
        uint32_t                                               CountedBuckets = 0u;
        bool                                                   CountedRead    = false;
        bool                                                   Prepared       = false;
        std::size_t                                            FieldIndex     = 0u;
    };
} // namespace Desert::Graphic::System
