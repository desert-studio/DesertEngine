// Ported from UE 5.8 Engine/Source/Runtime/Landscape/Private/LandscapeGrass.cpp:2032-2080 (FGrassBuilderBase: the
// grid size from GrassDensity) and :2378-2520 (FAsyncGrassBuilder::Build, its grid branch), adapted: the instances
// are built on the GPU once per world tile of a world-aligned grid around the view and kept while the tile is
// within the cull radius (GRASS-TILE-1, Programs/Grass/GrassGenerate.shader; UE builds them on worker threads per
// landscape component into HISM tiles), culled per view into the drawn lists, and drawn by indirect draws through
// the mesh renderer's instanced cells (GpuInstances.hpp) instead of a HISM component.
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRendererDetail.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassDistanceLaw.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRowBudget.hpp>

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
    using namespace GrassDetail;

    GrassFieldLens MakeGrassFieldLens( const GrassQuality& quality, const ViewFrame& frame )
    {
        const bool perspective = std::abs( frame.Projection[2][3] ) != 0.0f;
        GrassFieldLens lens{
             .DistanceScale = quality.CullDistanceScale *
                              DrawDistanceScale( Geometry::LODView{ frame.CameraPosition, frame.Projection } ),
             .PixelsPerUnit =
                  perspective && frame.Split.Render.Width > 0u
                       ? std::abs( frame.Projection[0][0] ) * 0.5f * static_cast<float>( frame.Split.Render.Width )
                       : 0.0f };
        const float lodPixels = quality.LodScreenPixels;
        if ( lodPixels > 0.0f )
            lens.FarLodScale = lens.PixelsPerUnit / lodPixels;
        return lens;
    }

    Common::BoolResultStr GrassRenderer::Initialize()
    {
        // GRASS-CULL-2: GrassCull reads and writes the varieties' buffers by device address (the
        // variety table).
        if ( !EngineContext::GetInstance().GetCapabilities().SupportsBufferDeviceAddress )
            return Common::MakeError( "GrassRenderer: the grass passes address their varieties' buffers by device "
                                      "address, and the device has no bufferDeviceAddress" );
        auto* shaders = Runtime::ResourceRegistry::GetShaderService();
        for ( const auto& [name, into] :
              { std::pair{ "GrassGenerate", &m_Generate }, std::pair{ "GrassCull", &m_Cull },
                std::pair{ "GrassDrawCompact", &m_DrawCompact } } )
        {
            const auto shader = shaders->GetByName( name );
            if ( !shader )
                return Common::MakeError( std::format( "GrassRenderer: missing shader '{}'", name ) );
            const auto made = ComputePipeline::Create( { .Shader = shader, .DebugName = name } );
            if ( !made )
                return Common::MakeError( std::format( "GrassRenderer: {}", made.GetError() ) );
            *into = made.GetValue();
        }
        return BOOLSUCCESS;
    }

    Desert::Mesh* GrassRenderer::BladeStrip( const uint32_t segments )
    {
        auto& strip = m_BladeStrips[segments];
        if ( strip )
            return strip.get();
        // A strip in blade space: Position = (side -1/+1, height share 0..1, 0); the vertex stage bends, tapers
        // and places it (Vertex_GrassBlade.glslh). The normal frame is the stage's too.
        std::vector<Vertex>  vertices;
        std::vector<Index>   indices;
        std::vector<Submesh> submeshes;
        for ( uint32_t level = segments;; level = std::max( 1u, level / 2u ) )
        {
            Submesh sm{};
            sm.Name         = std::format( "Blade{}", level );
            sm.VertexOffset = static_cast<uint32_t>( vertices.size() );
            sm.IndexOffset  = static_cast<uint32_t>( indices.size() * 3u );
            const GrassBladeStripLevel blade = MakeGrassBladeStripLevel( level );
            sm.VertexCount                   = static_cast<uint32_t>( blade.Vertices.size() );
            sm.IndexCount                    = static_cast<uint32_t>( blade.Indices.size() * 3u );
            vertices.insert( vertices.end(), blade.Vertices.begin(), blade.Vertices.end() );
            indices.insert( indices.end(), blade.Indices.begin(), blade.Indices.end() );
            sm.Transform   = glm::mat4( 1.0f );
            sm.BoundingBox = Common::Math::AABB{ glm::vec3( -1.0f, 0.0f, 0.0f ), glm::vec3( 1.0f, 1.0f, 0.0f ) };
            submeshes.push_back( std::move( sm ) );
            if ( level == 1u )
                break;
        }
        // THE SMALL BUCKET (FPS-GRASS-RASTER; UE r.MinScreenRadiusForDepthPrepass over the grass HISM's
        // per-instance LOD): one more submesh over the coarsest level's own ranges - the same one-segment blade,
        // no new vertex - so the coarsest level's instances past the distance where every blade stands below
        // kMinScreenRadiusForDepthPrepass of the screen (GrassCull: p.Lod.w) draw as a bucket of their own, one
        // indirect draw, which the masked depth prepass leaves to the G-buffer (VarietyGpu::PrepassBuckets).
        // Without it the coarsest level runs from 2 x LodDistance to the field's end and is never small.
        {
            Submesh smallBucket = submeshes.back();
            smallBucket.Name    = "BladeSmall";
            submeshes.push_back( std::move( smallBucket ) );
        }
        strip = std::make_shared<StaticMesh>( vertices, indices, submeshes, std::vector<MeshVertexStreams>{} );
        if ( const auto uploaded = strip->Invalidate(); !uploaded.IsSuccess() )
        {
            LOG_ERROR( "[Grass] the {}-segment blade strip was not uploaded: {}", segments, uploaded.GetError() );
            strip.reset();
            return nullptr;
        }
        return strip.get();
    }

    // RISK 9 (UE ParallelFor MinBatchSize): a PlanVariety slice holds at least this many plans - a field of fewer
    // than twice as many varieties is planned by one task, with no hand-out cost.
    constexpr std::size_t kMinGrassPlansPerTask = 8;

    // FPS-GRASS-PLAN (UE FSceneRenderer setup tasks): the frame PrepareFrame fills on the render thread, PlanFrame
    // completes on its task and CommitFrame consumes after the join. The vectors are kept across frames.
    struct GrassRenderer::GrassFramePlan
    {
        const ViewFrame*    Frame  = nullptr;
        const MeshRenderer* Meshes = nullptr;
        ViewVolumes         Volumes{};
        GrassOcclusion      Occlusion{};
        bool                Parallel = false;
        bool                Ready    = false; // PrepareFrame planned varieties CommitFrame has not consumed
        // The planned varieties, in field and variety order, each key once (a repeat is dropped: RepeatedKey).
        std::vector<VarietyPlan> Varieties;
        // The keys Varieties holds: one VarietyGpu is prepared once a frame (FPS-DEVLOST11).
        std::unordered_set<uint64_t> Keys;
        // CommitFrame's: per m_Queue field whether its buffer is in this frame's graph.
        std::vector<uint8_t> FieldReady;
        // LOOK-1208 D3 / GRASS-AA-FINISH D1: the Foliage quality this frame's varieties grow under
        // (PrepareVariety's placement) - the view's (m_Quality) with its CullDistanceScale at the reach and its
        // DenseShare at the dense radius the view's rows pay for (AssignRowBudgets).
        GrassQuality Quality{};
        // The reach last said (AssignRowBudgets: one log line a change of it).
        GrassReach SaidReach{};
        // The planned varieties' tile grids (AssignRowBudgets: the dense radius and the reach the tile slots pay
        // for), reused.
        std::vector<GrassTileGrid> TileGrids;
    };

    GrassRenderer::GrassRenderer( SceneRenderer* sceneRenderer, const std::shared_ptr<Framebuffer>& targetFramebuffer )
         : RenderSystem( sceneRenderer, targetFramebuffer )
    {
    }

    GrassRenderer::~GrassRenderer() = default;

    GrassRenderer::VarietyGpu* GrassRenderer::PrepareVariety( const GrassVarietyDraw& variety, Desert::Mesh& mesh,
                                                              const ViewFrame& frame, const ViewVolumes& volumes,
                                                              const MeshRenderer& meshes,
                                                              const uint64_t fieldRevision, VarietyPlan& plan )
    {
        // The frame's quality: its CullDistanceScale and DenseShare are the reach and the dense radius the view's
        // rows pay for (AssignRowBudgets).
        const GrassPlacement  p    = ScaledPlacement( variety.Placement, m_Plan->Quality );
        const float           cell = CellSizeCm( p );
        // Every distance of the field is authored for a 90-degree lens and read through this view's (UE scales the
        // grass HISM's cull distances by CalculateFieldOfViewDistanceScale the same way): a zoomed scope draws the
        // field out to k times its EndCullDistance and picks the blade's levels at k times its LodDistance, so a
        // patch at 100 m through a 12-degree lens looks as it does at ~10 m through a 90-degree one.
        const Geometry::LODView lensView{ frame.CameraPosition, frame.Projection };
        const float             lens        = DrawDistanceScale( lensView );
        const bool              perspective = std::abs( frame.Projection[2][3] ) != 0.0f;
        const float             radius      = p.EndCullDistance * lens;
        // The floor of the share of cells generated (GrassGenerate LensShare): 1 / k through a zoomed lens - flat
        // ground far away, where it holds the authored lens's instances per pixel; slopes facing the camera and
        // ground under it keep more, up to every cell.
        const float             keepShare   = std::min( 1.0f, 1.0f / std::max( lens, 1.0e-6f ) );
        const auto&             submeshes   = mesh.GetSubmeshes();
        // A blade draws one level per bucket (submesh b = bucket b, by distance). A mesh draws one bucket per
        // level of its LOD chain, every instance in the coarsest level whose screen size it is still below (UE
        // grass HISM: the instance's LOD by ComputeStaticMeshLOD's screen size, Geometry::SelectLODFromBounds) -
        // the levels are the mesh asset's own, its records (level L x submesh) each draw that level's index range.
        // The sizes are the field chain (Mesh::GetFieldLODScreenSizes): a field's sparse cards coarsen by the
        // pixels they cover.
        const std::vector<float>& screenSizes = mesh.GetFieldLODScreenSizes();
        const uint32_t            levels =
             variety.Blade ? 1u
                                      : std::max( 1u, std::min( Geometry::MaxAvailableLOD( submeshes ) + 1u,
                                                                static_cast<uint32_t>( screenSizes.size() ) ) );
        const uint32_t buckets     = variety.Blade ? static_cast<uint32_t>( submeshes.size() ) : levels;
        if ( buckets > kLawBuckets )
        {
            LOG_ERROR( "[Grass] a variety draws {} buckets; GrassCull's law words hold at most {} - it is not drawn",
                       buckets, kLawBuckets );
            return nullptr;
        }
        // A blade's records come in sets, one per strip level (GpuInstances.hpp): set k
        // draws bucket s with level max(s, k) - set 0 is the camera's, a cascade draws the set its texel size asks
        // for (MeshRenderer::BladeShadowSet). A mesh has one set of records per level of its LOD chain.
        const uint32_t sets        = variety.Blade ? static_cast<uint32_t>( submeshes.size() ) : levels;
        const auto     records     = static_cast<uint32_t>( submeshes.size() ) * sets;
        const float    lodDistance = variety.Blade ? variety.Blade->LodDistance * lens : 0.0f;
        // The instance's bounding sphere in its local space: a blade's from its shape (the upright blade's
        // middle, reaching the farthest leaning tip - its own curvature draw and its root's tilt - and the wind's
        // sway), a mesh's from its bounds.
        float boundsRadius = 0.0f, boundsHeight = 0.0f;
        if ( variety.Blade )
        {
            const GrassBladeDraw& b = *variety.Blade;
            boundsHeight            = 0.5f * b.Height;
            boundsRadius            = boundsHeight * ( 1.0f + b.Curvature * ( 1.0f + b.CurvatureSpread ) ) +
                           b.Height * std::sin( glm::radians( b.Tilt ) ) + b.MaxWidth + variety.Wind.Strength;
        }
        else
        {
            const Common::Math::AABB bounds = Geometry::LocalBounds( submeshes );
            const glm::vec3          centre = ( bounds.Min + bounds.Max ) * 0.5f;
            boundsHeight                    = centre.y;
            boundsRadius                    = GrassFarLodRadius( bounds );
        }
        // THE FAR LOD (GPU-FRAME-4 blades, GPU-FRAME-6 meshes; UE grass HISM: an instance's LOD and its cull by
        // its screen size): the distance at which the variety's bounding radius at scale 1 stands at the Foliage
        // quality's LodScreenPixels render pixels through this view's lens (GrassFieldLens::PixelsPerUnit - render
        // pixels, so the LOD follows the pixels the view has). GrassGenerate reads it as p.Lod.z into
        // GrassFieldShare.glslh GrassFarLodShare - for a blade through GrassBladeLodAt (its strip level, and the
        // far-LOD share whose survivors widen), for a mesh through GrassMeshFarLod (the share, whose dropped
        // instances shrink out by GrassMeshShrink) - written into the instance's bucket and its scale, so the
        // GBuffer, the masked depth prepass and every shadow cascade draw the same. 0 = no far LOD: no quality
        // value, an orthographic lens or no render extent (PixelsPerUnit 0).
        const GrassFieldLens fieldLens      = UnpackGrassFieldLens( frame.GrassLens );
        const float          farLodDistance = boundsRadius * fieldLens.FarLodScale;
        const double moved = ScatterReach( variety, cell );
        // FPS-GRASS-PLAN: the entry is the render thread's (PrepareFrame / CommitFrame insert it): a task never
        // inserts into m_Varieties.
        VarietyGpu& gpu = *plan.Gpu;
        // The distance past which a blade's coarsest level is its small bucket (BladeStrip's BladeSmall).
        float        smallDistance = 0.0f;
        {
            const GrassPlacement& placement = variety.Placement;
            const float maxScale = std::max( { placement.ScaleX.y, placement.ScaleY.y, placement.ScaleZ.y, 1.0e-3f } );
            // A blade's sphere already holds the sway; a mesh's is its bounds.
            gpu.Reach = ( std::abs( boundsHeight ) + boundsRadius ) * maxScale +
                        ( variety.Blade ? 0.0f : WindBoundsPad( variety.Wind ) );
            // THE SMALL BUCKETS (UE r.MinScreenRadiusForDepthPrepass; GpuInstancedRenderData::PrepassBuckets): the
            // first bucket whose every instance stands below kMinScreenRadiusForDepthPrepass of the screen through
            // this lens, in GrassGenerate's measure (radius x max(P00, P11) / 2 over the distance): a mesh's level
            // b >= 1 holds the instances below its half screen size - times the Foliage quality's
            // MeshLodDistanceScale, which selects the level as if the instance stood that much farther
            // (GrassCull GrassMeshLevel) - a blade's bucket b >= 1 the ones at least b x LodDistance away. Bucket 0
            // reaches the camera, so it is never small.
            gpu.PrepassBuckets = buckets;
            const float screenMultiple =
                 std::max( 0.5f * std::abs( frame.Projection[0][0] ), 0.5f * std::abs( frame.Projection[1][1] ) );
            // A blade's last bucket is the small one (BladeStrip's BladeSmall): the coarsest level's instances
            // from the distance where the largest blade - the bounding radius at the largest scale - stands below
            // kMinScreenRadiusForDepthPrepass of the screen in the same measure (GrassCull p.Lod.w). 0: none (an
            // orthographic lens) - the bucket stays empty and in the pair. Its levels' buckets keep their rings.
            if ( variety.Blade && perspective && buckets > 1u )
            {
                smallDistance = screenMultiple * boundsRadius * maxScale / kMinScreenRadiusForDepthPrepass;
                gpu.PrepassBuckets = buckets - 1u;
            }
            const uint32_t stripLevels = variety.Blade && buckets > 1u ? buckets - 1u : buckets;
            for ( uint32_t b = 1; perspective && b < stripLevels; ++b )
            {
                float largest = 1.0f;
                if ( variety.Blade && lodDistance > 0.0f )
                    largest = screenMultiple * boundsRadius * maxScale / ( static_cast<float>( b ) * lodDistance );
                else if ( !variety.Blade && b < screenSizes.size() )
                    largest = 0.5f * screenSizes[b] * m_Quality.MeshLodDistanceScale;
                if ( largest < kMinScreenRadiusForDepthPrepass )
                {
                    gpu.PrepassBuckets = b;
                    break;
                }
            }
            // What a cascade picks a blade's shadow LOD and density by (GpuInstanceBladeShadowLod): the tallest
            // blade, the strip, where the generator's thinning starts (GrassGenerate p.Cull.x) and the world size
            // of one of this view's pixels per cm of distance (a cascade texel of size T is as fine as a pixel at
            // T / PixelSpread).
            gpu.ShadowLod = {};
            if ( variety.Blade )
            {
                const float tanHalfY = 1.0f / std::max( 1.0e-6f, std::abs( frame.Projection[1][1] ) );
                const auto  rows     = static_cast<float>( std::max( 1u, frame.Split.Render.Height ) );
                gpu.ShadowLod        = { .Height      = variety.Blade->Height * maxScale,
                                         .Segments    = variety.Blade->Segments,
                                         .Levels      = static_cast<uint32_t>( submeshes.size() ),
                                         .StartCull   = p.StartCullDistance * lens,
                                         .PixelSpread = perspective ? 2.0f * tanHalfY / rows : 0.0f };
            }
        }
        // GRASS-STABLE, THE GPU'S STATS (GrassCull FinalizeFull), FramesInFlight frames old: the drawn counts the
        // profiler shows and the records dropped past RowBudget the log says (PrepareFrame) - nothing below is sized
        // or gated by them (UE Nanite: the visible-cluster stats are read back, the buffers never follow them).
        // Only a copy carrying this variety's StatsMark is its own (a range handed out anew, or a remade pool,
        // holds none of its writes yet). FPS-GRASS-PLAN: read by ReadVarietyFeedback on the render thread before
        // this ran.
        const std::array<uint32_t, 2u * kLawBuckets + kFeedbackTailWords>& counted = plan.Counted;
        gpu.Drawn                                                                 = std::nullopt;
        gpu.DrawnCascades                                                         = {};
        gpu.DrawnCameraTriangles                                                  = 0u;
        if ( plan.CountedRead && plan.CountedBuckets == buckets && counted[buckets] == gpu.StatsMark )
        {
            gpu.Drawn = glm::uvec3( counted[buckets + 1u], counted[buckets + 2u], counted[buckets + 3u] );
            for ( uint32_t v = 0; v < kGrassCascadeLists; ++v )
                gpu.DrawnCascades[v] = counted[buckets + 4u + v];
            for ( uint32_t b = 0; b < buckets; ++b )
                gpu.DrawnCameraTriangles += static_cast<uint64_t>( counted[buckets + kFeedbackCameraWord + b] ) *
                                            BucketTriangles( submeshes, b, variety.Blade.has_value() );
            m_FrameDropped.Records += counted[buckets + kFeedbackDroppedWord];
            m_FrameCut += counted[buckets + kFeedbackCutWord];
        }

        // GRASS-GPU-BASES, THE LISTS' BUCKETS (UE 5 InstanceCulling: count, prefix, write - the frame's counts on the
        // GPU give each bucket its first; Nanite MaxVisibleClusters: the list's room is the budget, never a sum of
        // CPU guesses): every list holds RowBudget records - the law keeps at most RowBudget rows, each in one
        // bucket - and GrassCull's FIRSTS (mode 1's last group) writes each bucket's first and capacity, the
        // exclusive prefix of the frame's counts and the count, before mode 8 appends. The CPU writes 0 there: no
        // ring of the cull radius sizes a bucket, so neither a zooming lens nor a moved LOD distance remakes a list.
        // GRASS-MEM, THE TRACED LIST: the variety's share of the view's traced rows and the radius whose disc holds
        // at most that many records (a mesh with levels may hold a record twice, its fade twin: LawChunk) - the
        // records inside the radius are at most the share however the buckets split them, and FIRSTS cuts its
        // prefix at TraceRows.
        const uint32_t traceRows   = plan.TraceRows;
        const float    traceRadius =
             TraceRadius( traceRows, plan.RowBudget, !variety.Blade && buckets > 1u ? 2u : 1u, cell, moved );
        // This frame's, whether or not the lists are remade below; the sphere's centre is the field eye of the
        // frame's plan (ApplyVariety).
        gpu.TraceRows     = traceRows;
        gpu.TraceSphere.w = traceRadius;

        // FPS-ARCH-GRASSROWS (UE GPU Scene: an instance's data persists, the views' lists hold ids): THE ROWS are
        // the law's - one mat4 per row, written by LawChunk, the culled lists only name them. A row's index is its
        // offset in 64-byte rows (InstancesBase): the pool's 256-byte alignment keeps every range on a whole row.
        // GRASS-STABLE: RowBudget rows from RowBase of the view's one range (m_ViewRows, AssignRowBudgets) - a
        // view of it, never a range of the pool of its own, so a share that moves (the plan's set of varieties)
        // moves the rows inside the fixed range and hands out nothing (a moved Instances is a new law generation,
        // LawKey: its address and room). No range (it was refused, logged there) or no share: no rows to law.
        // MEM-BUDGET4 D2: the candidates are the same share of the view's (ViewCandidatesOf), handed out with
        // the rows; a view that holds no candidates (refused, logged there) draws no grass either.
        if ( m_ViewRows.Bytes == 0u || m_ViewCandidates.Bytes == 0u || plan.RowBudget == 0u )
            return nullptr;
        gpu.Instances = PoolRange{ m_ViewRows.Offset + uint64_t{ plan.RowBase } * sizeof( glm::mat4 ),
                                   uint64_t{ plan.RowBudget } * sizeof( glm::mat4 ) };
        // GRASS-MEM: every list is RowBudget records (below), so a moved share remakes them (the candidates move
        // with the rows, ViewCandidatesOf);
        // GRASS-GPU-BASES: and a moved share of the traced rows remakes TraceIds, TraceRows ids. Nothing else of
        // the frame (no bucket's count, no lens) sizes a list.
        const bool rowsMoved = gpu.RowBudget != plan.RowBudget;
        gpu.RowBudget        = plan.RowBudget;
        gpu.SetupFirst       = plan.RowBase;

        if ( gpu.Mesh != &mesh || gpu.Buckets != buckets || rowsMoved || gpu.TraceListRows != traceRows ||
             gpu.Args.Bytes == 0u || gpu.List != volumes.List || gpu.CascadeMask != volumes.CascadeMask )
        {
            gpu.List          = volumes.List;
            gpu.Mesh          = &mesh;
            gpu.Buckets       = buckets;
            gpu.TraceListRows = traceRows;
            if ( gpu.Index == 0 )
                gpu.Index = ++m_NextIndex;
            // GRASS-VIEW-LAW-1: the id lists below are written and read by the GPU alone, so they live in
            // device-local memory (StorageBuffer::CreateDeviceLocal), not in the host-visible device heap, and so
            // do the rows they name (Instances, REGRESS-CACHE-1: three regions of the lists' capacity, below).
            const auto submeshCount = static_cast<uint32_t>( submeshes.size() );
            const auto tableWord    = static_cast<uint32_t>( GpuInstanceArgsOffset( records ) / 4u );
            const auto argBytes     = ( tableWord + buckets * kBucketWords ) * 4u;
            // CPU-GRASS-POOL-5: the lists are ranges of the shared pools; what a failure below leaves handed out
            // is released by the next (re)build's Allocate, and Args stays empty so this block runs again.
            ++gpu.Builds;
            gpu.ArgsEpoch     = 0u;
            const auto refuse = [this, &gpu]() noexcept -> VarietyGpu*
            {
                m_ArgsPool.Release( gpu.Args );
                return nullptr;
            };
            // The records' static half: record L x submeshCount + si draws submesh si at level L (a submesh with a
            // shorter chain its coarsest level, one without a chain its base range); a blade's record k x
            // submeshCount + s draws strip level max(s, k) for bucket s (set k, the shadow LOD). instanceCount and
            // firstInstance are GrassCull's (FinalizeFull, FinalizeCamera). The bucket table: each bucket's count,
            // first instance and capacity - GrassCull's every frame (GRASS-GPU-BASES: FIRSTS, the prefix of the
            // frame's counts; 0 here) - and a mesh level's half screen size. The header's capacity is the list's,
            // RowBudget.
            std::vector<uint32_t>& args = gpu.ArgsWords;
            args.assign( argBytes / 4u, 0u );
            args[0] = buckets;
            args[1] = gpu.RowBudget;
            args[2] = records;
            for ( uint32_t level = 0; level < sets; ++level )
                for ( uint32_t si = 0; si < submeshCount; ++si )
                {
                    const auto& sm     = submeshes[variety.Blade ? std::max( si, level ) : si];
                    uint32_t*   record = &args[GpuInstanceArgsOffset( level * submeshCount + si ) / 4u];
                    if ( sm.LODs.empty() )
                    {
                        record[0] = sm.IndexCount;
                        record[2] = sm.IndexOffset;
                    }
                    else
                    {
                        const auto& lod = sm.LODs[std::min<size_t>( level, sm.LODs.size() - 1 )];
                        record[0]       = lod.IndexCount;
                        record[2]       = lod.IndexOffset;
                    }
                    record[3] = sm.VertexOffset;
                }
            if ( !variety.Blade )
                for ( uint32_t b = 0; b < buckets; ++b )
                    args[tableWord + b * kBucketWords + 3u] = std::bit_cast<uint32_t>( 0.5f * screenSizes[b] );
            // CPU-GRASS-POOL-5: device-local ranges of the args pool, written by one range upload each after the
            // pool's Commit (CommitListPools), no longer host-visible buffers of their own.
            if ( !m_ArgsPool.Allocate( gpu.Args, argBytes ) )
            {
                LOG_ERROR(
                     "[Grass] variety {:016x}: its argument records ({} bytes) were not handed out (the args "
                     "pool is at a storage buffer's 4 GB)",
                     variety.Key, argBytes );
                return nullptr;
            }
            // The camera's list (GRASS-VIS): the same records and bucket table, its own counts and firsts (the
            // camera's prefix, GRASS-GPU-BASES); CameraArgs adds the phase words, and only an HZB-tested list has
            // phase 2's records (PlanesAndHzb); its candidates are its rows' share of the view's (MEM-BUDGET4 D2,
            // ViewCandidatesOf). What this frame's list does not use is a one-word stand-in (the passes bind it,
            // Hzb.w / Mode.y keep it idle).
            {
                // GRASS-GPU-BASES: RowBudget ids a list - the law's rows, each in at most one bucket of it.
                const uint64_t idBytes = uint64_t{ std::max( gpu.RowBudget, 1u ) } * kGrassIdBytes;
                bool           handed  = m_IdsPool.Allocate( gpu.CameraIds, idBytes );
                // The full list (GrassCull.shader CullInstance): the records the views keep, in Args' buckets.
                handed = handed && m_IdsPool.Allocate( gpu.FullIds, idBytes );
                // GRASS-MEM, the traced list: the full list's records inside the ray-tracing cull radius, in
                // buckets of their own - the same records and bucket table, its own counts, firsts and capacities
                // (GrassCull.shader CullInstance; GRASS-GPU-BASES: FIRSTS, its prefix cut at TraceRows): TraceRows
                // ids, the records inside the radius however the buckets split them (TraceRadius).
                const uint64_t traceIdBytes = uint64_t{ std::max( traceRows, 1u ) } * kGrassIdBytes;
                handed                      = handed && m_IdsPool.Allocate( gpu.TraceIds, traceIdBytes );
                std::vector<uint32_t>& traceArgs = gpu.TraceArgsWords;
                traceArgs.assign( args.begin(), args.end() );
                traceArgs[1] = traceRows;
                handed       = handed && m_ArgsPool.Allocate( gpu.TraceArgs, traceArgs.size() * 4u );
                // The lists hold ids of the law's rows (FPS-ARCH-GRASSROWS; Instances, RowBudget rows).
                std::vector<uint32_t>& cameraArgs = gpu.CameraArgsWords;
                cameraArgs.assign( args.begin(), args.end() );
                cameraArgs.resize( args.size() + static_cast<size_t>( buckets ) * kPhaseWords, 0u );
                handed = handed && m_ArgsPool.Allocate( gpu.CameraArgs, cameraArgs.size() * 4u );
                if ( !handed )
                {
                    // No Args: this block runs again next frame, as a pool that was not made is (UpdateTiles).
                    LOG_ERROR( "[Grass] variety {:016x}: its id lists ({} bytes) or camera records were not "
                               "handed out (a pool is at a storage buffer's 4 GB); they are handed out anew next "
                               "frame",
                               variety.Key, idBytes );
                    return refuse();
                }
            }
            if ( volumes.List == CameraList::PlanesAndHzb )
                gpu.PostArgsWords.assign( args.begin(), args.end() );
            else
                gpu.PostArgsWords.assign( 4u, 0u ); // a one-word stand-in the passes bind and never touch
            if ( !m_ArgsPool.Allocate( gpu.PostArgs, gpu.PostArgsWords.size() * 4u ) )
            {
                LOG_ERROR( "[Grass] the camera list's phase-2 records were not handed out (the args pool is at a "
                           "storage buffer's 4 GB)" );
                return refuse();
            }
            // The cascades' lists (GPU-COST-21): per cascade view this frame draws a copy of the records and the
            // bucket table, list k's RowBudget ids at k x RowBudget of CascadeIds (GRASS-GPU-BASES: FIRSTS writes
            // its bucket firsts, k x RowBudget + the prefix of the frame's counts); then its rest twin
            // (GRASS-SHADOW-1): the records once more, for the rest-pose casters at each bucket's end, and one
            // rest count per bucket (GrassGenerate.shader appends, GrassCull.shader FinalizeCascades).
            const auto recordsWord = static_cast<uint32_t>( GpuInstanceArgsOffset( 0u ) / 4u );
            gpu.CascadeMask        = volumes.CascadeMask;
            gpu.CascadeArgWords    = static_cast<uint32_t>( args.size() ) + ( tableWord - recordsWord ) + buckets;
            gpu.CascadeRestShift   = argBytes - recordsWord * 4u;
            std::vector<uint32_t>& cascadeArgs = gpu.CascadeArgsWords;
            cascadeArgs.clear();
            uint64_t cascadeIdBytes = 16u; // no live view: one-word stand-ins the passes bind
            if ( const auto lists = static_cast<uint32_t>( std::popcount( volumes.CascadeMask ) ); lists > 0u )
            {
                cascadeIdBytes = std::max<uint64_t>( uint64_t{ lists } * gpu.RowBudget, 1u ) * kGrassIdBytes;
                cascadeArgs.reserve( static_cast<size_t>( gpu.CascadeArgWords ) * lists );
                for ( uint32_t k = 0; k < lists; ++k )
                {
                    cascadeArgs.insert( cascadeArgs.end(), args.begin(), args.end() );
                    cascadeArgs.insert( cascadeArgs.end(), args.begin() + recordsWord, args.begin() + tableWord );
                    cascadeArgs.insert( cascadeArgs.end(), buckets, 0u );
                }
            }
            else
                cascadeArgs.assign( 4u, 0u );
            if ( !m_IdsPool.Allocate( gpu.CascadeIds, cascadeIdBytes ) ||
                 !m_ArgsPool.Allocate( gpu.CascadeArgs, cascadeArgs.size() * 4u ) )
            {
                LOG_ERROR(
                     "[Grass] variety {:016x}: the cascade lists ({} bytes of ids) were not handed out (a pool "
                     "is at a storage buffer's 4 GB)",
                     variety.Key, cascadeIdBytes );
                return refuse();
            }
            // CPU-GRASS-POOL-7: one params record of the params pool (kept over a rebuild) and the feedback's
            // range of the shared readback pool (kept when it fits), and a new mark on every (re)build: the
            // copies the frames in flight hold were written under the earlier layout.
            if ( gpu.Params.Bytes == 0u && !m_ParamsPool.Allocate( gpu.Params, sizeof( GrassParamsGpu ) ) )
            {
                LOG_ERROR( "[Grass] variety {:016x}: its params record was not handed out (the pool is at a "
                           "storage buffer's 4 GB)",
                           variety.Key );
                return refuse();
            }
            if ( const uint64_t feedbackBytes = ( 2u * buckets + kFeedbackTailWords ) * 4u;
                 ( gpu.Feedback.Bytes < feedbackBytes || gpu.Feedback.Bytes >= feedbackBytes + 16u ) &&
                 !m_FeedbackPool.Allocate( gpu.Feedback, feedbackBytes ) )
            {
                LOG_ERROR( "[Grass] variety {:016x}: its feedback ({} bytes) was not handed out (the pool is at a "
                           "storage buffer's 4 GB)",
                           variety.Key, feedbackBytes );
                return refuse();
            }
            m_StatsMarks  = m_StatsMarks + 1u == 0u ? 1u : m_StatsMarks + 1u;
            gpu.StatsMark = m_StatsMarks;
            // FPS-GRASS-PLAN: a new shape buffer (a blade's) or none, made by CommitVarietyObjects.
            gpu.ShapeRemade = true;
        }
        if ( variety.Blade )
        {
            const GrassBladeDraw&    b = *variety.Blade;
            const size_t             cards = std::min( b.Cards.size(), gpu.ShapeData.Blade.Cards.size() );
            gpu.ShapeData = GrassBladeShapeGpu{ .Blade = GrassBladeShapeDataGpu{
                 .Size = glm::vec4( b.Height, b.Stiffness, b.Curvature, static_cast<float>( cards ) ),
                 .Bend = glm::vec4( b.CurvatureSpread, b.BendSpread, b.TrampledLength, 0.0f ) } };
            std::copy_n( b.Cards.begin(), cards, gpu.ShapeData.Blade.Cards.begin() );
            // FPS-GRASS-HULL: the cards' cooked hulls (UE SubUV cutout), when the Foliage quality draws them.
            const size_t hullVec4s = cards * kGrassBladeHullClasses * kGrassBladeHullBands / 2u;
            if ( m_Quality.BladeCardHull && b.CardHulls.size() >= hullVec4s && b.HullTexels.x > 0.0f &&
                 b.HullTexels.y > 0.0f )
            {
                std::copy_n( b.CardHulls.begin(), hullVec4s, gpu.ShapeData.Hull.begin() );
                // FPS-GRASS-RASTER-2: the one-segment strip's fitted trapezoid per card x class.
                for ( size_t k = 0u; k < cards * kGrassBladeHullClasses; ++k )
                    gpu.ShapeData.HullLine[k] =
                         GrassBladeHullLine( &gpu.ShapeData.Hull[k * kGrassBladeHullBands / 2u] );
                gpu.ShapeData.HullTexels = glm::vec4( b.HullTexels, 1.0f, 0.0f );
            }
            // GRASS-ZERO D3: the variety's thin-geometry floor in render pixels (0: none; GrassBladeHull.glslh).
            gpu.ShapeData.HullTexels.w = b.MinScreenWidth;
            // The variety's rows of this frame's raster stream (GRASS-VIS): law row i is row VisibilityRow + i of
            // the view's visibility buffer, its setup record tells the resolve which strip level drew it.
            // GRASS-VISROWS (UE Nanite: one MaxVisibleClusters range shared by all; the TLAS's TraceRows): ONE
            // range of RowBudget rows shared by the variety's buckets, keyed by the law row - the law keeps at
            // most RowBudget rows, while the buckets' capacities (each up to RowBudget) summed reached 15 x it and
            // the view's rows past the 2^(32 - kVisTriangleBits) a visibility word addresses. The view's shares
            // sum to at most ViewRowBudget (AssignRowBudgets), so its blade rows do too. GRASS-GPU-BASES: the
            // blades' rows come first, [0, B), and the view's mesh range follows them (PlanFrame); a bucket's
            // slots are the GPU's, so the setup's level is the bucket its append took (no CPU bucket table).
            gpu.VisibilityRow = static_cast<uint32_t>( m_VisibilityRows );
            m_VisibilitySectionFirstRows.push_back( gpu.VisibilityRow );
            m_VisibilityRows += gpu.RowBudget;
            gpu.ShapeData.Blade.Visibility =
                 glm::uvec4( gpu.VisibilityRow, b.Segments, std::min( buckets, kGrassBladeVisibilityMaxBuckets ),
                             gpu.RowBudget ); // w = the rows it owns (its resolve's bound)
            // CPU-GRASS-POOL-5: the raster's instance index is a slot of the shared ids pool; less x, the
            // variety's. GRASS-VISROWS: z = the variety's first row of InstanceTransforms - an id less z is its
            // law row.
            // GRASS-MEM: w = its first setup record (SetupFirst) - a record is its law row's, of the view's rows.
            gpu.ShapeData.Blade.Lists =
                 glm::uvec4( static_cast<uint32_t>( gpu.CameraIds.Offset / kGrassIdBytes ), 0u,
                             static_cast<uint32_t>( gpu.Instances.Offset / sizeof( glm::mat4 ) ), gpu.SetupFirst );
            // FPS-GRASS-PLAN: written into Shape by CommitVarietyObjects (render thread).
        }

        // GRASS-VIS-MESH-1: a mesh variety's sections each take rows of this frame's raster stream
        // (GrassMeshVisibilityGpu, Mesh/Surface/GrassMeshVisibility.glslh). GRASS-GPU-BASES (UE 5 Nanite: visible
        // clusters take rows of one MaxVisibleClusters range on the GPU, only when drawn): this half states what
        // one instance of level b takes (LevelRows[b]: one row per 128 of a drawn submesh's level-b triangles)
        // and reserves the section's kGrassMeshSectionRecords setup records; GrassCull's FIRSTS lays the drawn
        // instances' rows out of the view's mesh range (VarietyMeshRows, PlanFrame) into them. A section whose
        // table cannot be stated (more submeshes, levels or ranges than the table holds, a mesh without device
        // addresses, drawn submeshes sharing vertices) has none and stays in the masked prepass and the EQUAL
        // G-buffer (MeshRenderer admits only a tabled section), said once per section.
        if ( !variety.Blade )
        {
            // FPS-GRASS-PLAN: the rows and the tabled flags here; the tables are made and written by
            // CommitVarietyObjects (render thread).
            gpu.MeshVisibilityRows.resize( variety.Sections.size() );
            gpu.MeshVisibilityTabled.assign( variety.Sections.size(), uint8_t{ 0u } );
            if ( gpu.MeshUntabledSaid.size() != variety.Sections.size() )
                gpu.MeshUntabledSaid.assign( variety.Sections.size(), uint8_t{ 0u } );
            const auto&    geometry      = mesh.GetGeometry();
            const auto     submeshCount  = static_cast<uint32_t>( submeshes.size() );
            const uint64_t vertexAddress = geometry.Vertices ? geometry.Vertices->GetDeviceAddress() : 0u;
            const uint64_t indexAddress  = geometry.Indices ? geometry.Indices->GetDeviceAddress() : 0u;
            const uint64_t streamAddress = geometry.Streams ? geometry.Streams->GetDeviceAddress() : 0u;
            // A mesh without a stream buffer reads the default streams (MeshVertexStreams: white, UV1 0,0), as the
            // raster's binding 1 reads the shared default buffer: a zero stream address tells the resolve so
            // (GRASS-VIS-MESH-2; most grass meshes author no colours nor second UV).
            const bool addressed =
                 vertexAddress != 0u && indexAddress != 0u && ( !geometry.Streams || streamAddress != 0u );
            const bool fits = submeshCount <= kGrassMeshVisibilityMaxSubmeshes &&
                              buckets <= kGrassBladeVisibilityMaxBuckets && buckets <= kGrassMeshSectionLevels &&
                              buckets * submeshCount <= kGrassMeshVisibilityMaxRanges;
            constexpr uint32_t kRowTriangles = 1u << VirtualGeometry::kVisTriangleBits;
            for ( size_t s = 0; s < variety.Sections.size(); ++s )
            {
                const uint64_t          hidden = variety.Sections[s].HiddenSubmeshes;
                GrassMeshVisibilityGpu& rows   = gpu.MeshVisibilityRows[s];
                rows                           = GrassMeshVisibilityGpu{};
                uint32_t perInstance           = 0;
                for ( uint32_t level = 0; fits && level < buckets; ++level )
                {
                    uint32_t offset = 0;
                    for ( uint32_t si = 0; si < submeshCount; ++si )
                    {
                        if ( ( ( hidden >> si ) & 1u ) != 0u )
                            continue;
                        const auto     indices   = SubmeshIndices( submeshes[si], level );
                        const uint32_t triangles = indices.Count / 3u;
                        rows.Ranges[level * submeshCount + si] =
                             glm::uvec4( indices.First, triangles, offset, 0u );
                        offset += ( triangles + kRowTriangles - 1u ) / kRowTriangles;
                    }
                    rows.LevelRows[level / 4u][level % 4u] = offset;
                    perInstance                            = std::max( perInstance, offset );
                }
                // The raster names a vertex's submesh by its vertex range among the section's drawn submeshes
                // (Vertex_Instanced.glslh GrassMeshVisibilityRow): a drawn submesh with no range, or two drawn
                // ones sharing vertices, would write one's triangles under the other's rows - such a section is
                // not tabled.
                bool distinct = true;
                for ( uint32_t si = 0; fits && distinct && si < submeshCount; ++si )
                {
                    if ( ( ( hidden >> si ) & 1u ) != 0u )
                        continue;
                    const Submesh& one = submeshes[si];
                    if ( one.VertexCount == 0u )
                        distinct = false;
                    for ( uint32_t sj = si + 1u; distinct && sj < submeshCount; ++sj )
                    {
                        const Submesh& other = submeshes[sj];
                        if ( ( ( hidden >> sj ) & 1u ) == 0u &&
                             uint64_t{ one.VertexOffset } < uint64_t{ other.VertexOffset } + other.VertexCount &&
                             uint64_t{ other.VertexOffset } < uint64_t{ one.VertexOffset } + one.VertexCount )
                            distinct = false;
                    }
                }
                if ( !addressed || !fits || !distinct || perInstance == 0u )
                {
                    // Untabled (MeshVisibilityTabled 0): CommitVarietyObjects drops the table. A section all of
                    // whose drawn submeshes are hidden draws nothing and is not said.
                    if ( !( addressed && fits && distinct ) )
                    {
                        if ( gpu.MeshUntabledSaid[s] == 0u )
                            LOG_INFO( "[Grass] variety {:016x} section {}: not drawn through the visibility buffer "
                                      "(device addresses {}, {} submeshes x {} levels, distinct vertex ranges {}); "
                                      "it stays in the masked depth prepass and the G-buffer.",
                                      variety.Key, s, addressed, submeshCount, buckets, distinct );
                        gpu.MeshUntabledSaid[s] = 1u;
                    }
                    continue;
                }
                // The section's GrassMeshSectionRows records follow the view's law-row records in the setup
                // buffer (CommitBladeSetup sizes it by m_MeshSectionsReserved); FIRSTS writes them every frame.
                const uint64_t record = SetupViewRecords( m_ViewRows.Bytes ) +
                                        uint64_t{ kGrassMeshSectionRecords } * m_MeshSectionsReserved;
                ++m_MeshSectionsReserved;
                rows.Visibility = glm::uvec4( static_cast<uint32_t>( record ), 0u, buckets, submeshCount );
                const auto cameraFirst = static_cast<uint32_t>( gpu.CameraIds.Offset / kGrassIdBytes );
                rows.Slots             = glm::uvec4( gpu.RowBudget, cameraFirst, 0u, 0u );
                rows.Instances =
                     glm::uvec4( static_cast<uint32_t>( gpu.Instances.Offset / sizeof( glm::mat4 ) ), 0u, 0u, 0u );
                const uint64_t vertexAt = vertexAddress + geometry.VertexByteOffset;
                uint64_t       streamAt = 0u; // 0: the default streams
                if ( streamAddress != 0u )
                    streamAt = streamAddress + geometry.StreamByteOffset;
                const uint64_t indexAt = indexAddress + geometry.IndexByteOffset;
                rows.Geometry[0] =
                     glm::uvec4( static_cast<uint32_t>( vertexAt ), static_cast<uint32_t>( vertexAt >> 32u ),
                                 static_cast<uint32_t>( streamAt ), static_cast<uint32_t>( streamAt >> 32u ) );
                rows.Geometry[1] =
                     glm::uvec4( static_cast<uint32_t>( indexAt ), static_cast<uint32_t>( indexAt >> 32u ),
                                 geometry.VertexStride, static_cast<uint32_t>( sizeof( MeshVertexStreams ) ) );
                for ( uint32_t si = 0; si < submeshCount; ++si )
                {
                    const uint32_t drawn = ( ( hidden >> si ) & 1u ) == 0u ? 1u : 0u;
                    rows.Submeshes[si] =
                         glm::uvec4( submeshes[si].VertexOffset, submeshes[si].VertexCount, drawn, 0u );
                }
                gpu.MeshVisibilityTabled[s] = 1u;
                gpu.MeshUntabledSaid[s]     = 0u;
                m_MeshRowsWanted += uint64_t{ gpu.RowBudget } * rows.LevelRows[0][0];
            }
        }

        // RENDER-PARALLEL-SETUP: the rest of the variety's frame is its plan's (PlanVariety, pure, on a task) and
        // its apply's (ApplyVariety, serial); what they read of this half travels in @p plan.
        plan.Variety        = &variety;
        plan.MeshAsset      = &mesh;
        plan.Gpu            = &gpu;
        plan.Frame          = &frame;
        plan.Volumes        = &volumes;
        plan.Meshes         = &meshes;
        plan.Placement      = p;
        plan.FieldLens      = fieldLens;
        plan.Cell           = cell;
        plan.Lens           = lens;
        plan.Radius         = radius;
        plan.KeepShare      = keepShare;
        plan.LodDistance    = lodDistance;
        plan.FarLodDistance = farLodDistance;
        plan.BoundsRadius   = boundsRadius;
        plan.SmallDistance  = smallDistance;
        plan.BoundsHeight   = boundsHeight;
        plan.Buckets        = buckets;
        plan.Records        = records;
        plan.FieldRevision  = fieldRevision;
        // The world's snow depth (PlanVariety, params.Lean.z), read by PrepareFrame: the scene renderer is not a
        // task's to touch.
        plan.SnowDepth = m_FrameSnowDepth;
        return &gpu;
    }

    bool GrassRenderer::CommitVarietyObjects( const VarietyPlan& plan )
    {
        // Render thread, after PrepareVariety: what it decided, as GPU objects.
        const GrassVarietyDraw& variety = *plan.Variety;
        VarietyGpu&             gpu     = *plan.Gpu;
        if ( gpu.ShapeRemade )
        {
            gpu.Shape.reset();
            if ( variety.Blade )
                gpu.Shape =
                     ShaderResources::StorageBuffer::Create( "GrassBladeShape", sizeof( GrassBladeShapeGpu ), 13 );
            gpu.ShapeRemade = false;
        }
        if ( variety.Blade )
        {
            if ( !gpu.Shape )
            {
                LOG_ERROR( "[Grass] variety {:016x}: the blade shape buffer was not made", variety.Key );
                gpu.ShapeRemade = true; // made anew next frame
                return false;
            }
            // FPS-GRASS-RESOLVE-2: whether the view's blade setup records exist this frame (CommitBladeSetup),
            // which the visibility raster and "Grass: Visibility Resolve" read at Visibility.x + law row.
            // FPS-GRASS-BLADE-SETUP-BIND (UE GPUScene: a consumer binds the frame's buffer through the graph and
            // indexes it by offset): Lists.y = 1 records this frame, 0 none (Lists.z: PrepareVariety). The
            // records are read
            // through the bound GrassBladeSetupRecords block (GpuInstancedRenderData::SetupRecords, the reads
            // declared on the graph), bounded by its length - never at a device address this per-frame shape copy
            // held, which a growth of the records moved under every copy written before it.
            gpu.ShapeData.Blade.Lists.y = m_BladeSetupAddress != 0u && m_BladeSetup != nullptr ? 1u : 0u;
            if ( const auto wrote = gpu.Shape->SetData( &gpu.ShapeData, sizeof( gpu.ShapeData ) );
                 !wrote.IsSuccess() )
            {
                LOG_ERROR( "[Grass] the blade shape was not written: {}", wrote.GetError() );
                return false;
            }
            return true;
        }
        gpu.MeshVisibility.resize( gpu.MeshVisibilityTabled.size() );
        // FPS-GRASS-BLADE-SETUP: every section reads its instances' setup records - ONE an instance, the variety's
        // (GRASS-MEM, UE GPU Scene: law row i at SetupFirst + i of the view's setup records, never at a section's
        // raster-stream rows); 0: no records this frame.
        // FPS-GRASS-MESH-SETUP-3: the resolve reads records [SetupFirst, SetupFirst + RowBudget); they are handed
        // out only when that whole span lies inside this frame's setup buffer (CommitBladeSetup's
        // m_BladeSetupCapacity records - the view's rows, which the varieties' shares never pass), else none (no
        // mesh pixel resolved, said once).
        // FPS-GRASS-MESH-SETUP-5: handed out as a ROW OFFSET into the bound setup buffer (Slots.z; Slots.w = 1:
        // records this frame), never a device address - the resolve binds this frame's buffer through the graph
        // (GpuInstancedRenderData::SetupRecords) and bounds Slots.z + law row by its length.
        const size_t setupSection = MeshSetupSection( gpu.MeshVisibilityTabled );
        uint32_t     setupOffset  = 0u;
        bool         setupHeld    = false;
        if ( m_BladeSetupAddress != 0u && m_BladeSetup != nullptr && setupSection < gpu.MeshVisibilityRows.size() )
        {
            const uint64_t setupEnd = uint64_t{ gpu.SetupFirst } + uint64_t{ gpu.RowBudget };
            if ( setupEnd <= m_BladeSetupCapacity )
            {
                setupOffset = gpu.SetupFirst;
                setupHeld   = true;
            }
            else
            {
                static std::unordered_set<uint64_t> s_SetupPastBuffer;
                if ( s_SetupPastBuffer.insert( variety.Key ).second )
                    LOG_ERROR( "[Grass] variety {:016x}: its mesh setup records [{}, {}) pass the {}-row setup "
                               "buffer; its mesh sections resolve no pixel",
                               variety.Key, gpu.SetupFirst, setupEnd, m_BladeSetupCapacity );
            }
        }
        for ( std::size_t s = 0; s < gpu.MeshVisibilityTabled.size(); ++s )
        {
            std::shared_ptr<ShaderResources::StorageBuffer>& table = gpu.MeshVisibility[s];
            if ( gpu.MeshVisibilityTabled[s] == 0u )
            {
                table.reset();
                continue;
            }
            if ( !table )
                table = ShaderResources::StorageBuffer::Create( "GrassMeshVisibility",
                                                                sizeof( GrassMeshVisibilityGpu ), 13 );
            if ( !table )
            {
                LOG_ERROR( "[Grass] variety {:016x} section {}: its visibility table was not made; the section "
                           "stays in the masked depth prepass and the G-buffer this frame",
                           variety.Key, s );
                continue;
            }
            // FPS-GRASS-MESH-SETUP: where "Grass: Mesh Setup" wrote each drawn instance's record and every
            // section's mesh resolve reads it (FPS-GRASS-BLADE-SETUP: the setup section's first row).
            // FPS-GRASS-MESH-SETUP-5: z = that row as an offset into the bound setup buffer, w = 1 when the
            // records exist this frame (0: none, the resolve discards).
            gpu.MeshVisibilityRows[s].Slots.z = setupOffset;
            gpu.MeshVisibilityRows[s].Slots.w = setupHeld ? 1u : 0u;
            if ( const auto wrote = table->SetData( &gpu.MeshVisibilityRows[s], sizeof( GrassMeshVisibilityGpu ) );
                 !wrote.IsSuccess() )
            {
                LOG_ERROR( "[Grass] a mesh section's visibility rows were not written: {}", wrote.GetError() );
                table.reset();
            }
        }
        return true;
    }

    Desert::Mesh* GrassRenderer::DrawableMesh( const GrassVarietyDraw& variety )
    {
        Desert::Mesh* mesh = variety.Blade ? BladeStrip( variety.Blade->Segments ) : variety.Mesh;
        if ( mesh == nullptr || variety.Sections.empty() || !mesh->GetGeometry().IsResident() ||
             mesh->GetGeometry().IndexCount == 0 )
            return nullptr;
        return mesh;
    }

    bool GrassRenderer::RepeatedKey( std::unordered_set<uint64_t>& keys, const GrassVarietyDraw& variety )
    {
        // FPS-DEVLOST11, ONE PREPARE A FRAME (UE: a primitive's draw data is built once a frame, then only read):
        // a key names one VarietyGpu - its capacity, cascade words, pool ranges and sections. A second Prepare of
        // it in the same frame rebuilt that state after the first's applies had pushed it to the cull list and
        // the sections (two table rows over the same buffers in one cull dispatch, sections keyed alike). The key
        // (root, layer, grass type, variety) is the same variety drawn from the same buffers: the repeat is dropped.
        const bool repeated = !keys.insert( variety.Key ).second;
        if ( repeated )
        {
            // A content fault - said once per key, not once per frame (render thread only).
            static std::unordered_set<uint64_t> s_WarnedRepeatedKey;
            if ( s_WarnedRepeatedKey.insert( variety.Key ).second )
                LOG_ERROR( "[Grass] the grass queue holds variety key {:#x} more than once; the repeat is not "
                           "drawn (one variety is prepared once a frame)",
                           variety.Key );
        }
        return repeated;
    }

    void GrassRenderer::ApplyPlanned( VarietyPlan& plan, const FieldGpu& fieldGpu, const GrassFieldDraw& field,
                                      const ViewFrame& frame )
    {
        // Render thread, in variety order (CommitFrame): the serial apply of a prepared and planned variety.
        const GrassVarietyDraw& variety = *plan.Variety;
        Desert::Mesh* const     mesh    = plan.MeshAsset;
        DESERT_PROFILE_PHASES( varietyPhases );
        DESERT_PROFILE_PHASE( varietyPhases, "Grass variety: Apply params + tiles" );
        if ( !ApplyVariety( plan ) )
            return;
        VarietyGpu* const gpu = plan.Gpu;
        DESERT_PROFILE_PHASE( varietyPhases, "Grass variety: Register refs" );
        // CPU-GRASS-POOL-7: no buffer of the variety's own is imported - its params, chunks, segment
        // table and feedback are ranges of the shared pools CommitVarietyPools commits once after each
        // variety; CPU-GRASS-POOL-8: its rows, ids, records, candidates and law scales are ranges
        // of the pools CommitListPools commits once after the field loop, which sets the list refs.
        gpu->FieldRef    = fieldGpu.Ref;
        gpu->FieldBuffer = fieldGpu.Buffer;
        DESERT_PROFILE_PHASE( varietyPhases, "Grass variety: Keys + tile table" );
        m_Frame.push_back( gpu );
        if ( gpu->Drawn )
            DrawCounter::RecordGrass( gpu->Drawn->x, gpu->Drawn->y, gpu->Drawn->z, gpu->DrawnCascades,
                                      variety.Blade.has_value(), gpu->DrawnCameraTriangles );
        const auto revision = static_cast<uint64_t>( fieldGpu.Revision );
        gpu->FrameKey.push_back( static_cast<uint32_t>( revision ) );
        gpu->FrameKey.push_back( static_cast<uint32_t>( revision >> 32u ) );
        if ( gpu->FrameKey != gpu->GenerateKey )
        {
            gpu->GenerateKey = gpu->FrameKey;
            ++gpu->Generation;
        }
        gpu->LawKey.push_back( static_cast<uint32_t>( revision ) );
        gpu->LawKey.push_back( static_cast<uint32_t>( revision >> 32u ) );
        if ( gpu->LawKey != gpu->LawedKey )
        {
            gpu->LawedKey = gpu->LawKey;
            ++gpu->LawGeneration;
        }
        // GRASS-VIEW-LAW-1: nothing is generated per view - the law is GrassCull's, every frame, over
        // the build's chunks. The tile passes run on a frame that frees or builds tiles and read the
        // table written then (a per-frame-in-flight copy); a fresh pool's Init pass writes its words
        // first.
        const bool grown = gpu->TileGrowFrom != gpu->TilePages; // GRASS-VRAM-BUDGET-1
        bool       tiles = gpu->PoolFresh || grown || gpu->TileFrees != 0u || gpu->TileBuilds != 0u;
        if ( tiles )
        {
            // CPU-GRASS-POOL-2: the variety's run of the shared tile table, written once for every
            // variety (CommitTileTable, which marks a fresh pool made). CPU-GRASS-POOL-3: its words
            // are a range of the shared words pool, imported once after every variety
            // (CommitTileWords).
            gpu->TileTableBase = static_cast<uint32_t>( m_TileTableImage.size() );
            m_TileTableImage.insert( m_TileTableImage.end(), gpu->TileEntries.begin(), gpu->TileEntries.end() );
        }
        if ( tiles && ( gpu->PoolFresh || grown || gpu->TileFrees != 0u ) )
            m_FrameTileFree.push_back( gpu );
        if ( tiles && gpu->TileBuilds != 0u )
            m_FrameTileBuild.push_back( gpu );
        // The camera's list depends on last frame's depth when it is HZB-tested, so it is culled every
        // such frame; by the camera's planes alone it follows the generation's inputs (the planes are
        // among them), so it is culled when the variety generates.
        // Every frame: the camera's planes and the cascades' boxes are this frame's
        // (GRASS-CULL-UNIFY-1).
        m_FrameCull.push_back( gpu );
        DESERT_PROFILE_PHASE( varietyPhases, "Grass variety: Texture demand" );
        NoteVarietyTextureDemand( variety, *mesh, *field.Field, frame, plan.Placement.EndCullDistance,
                                  m_Quality.TextureMipBias );

        // CPU-GRASS-POOL-8: the sections name the list pools' buffers and refs, so they are built
        // after CommitListPools (below the field loop).
        m_FrameSubmits.push_back( FrameSubmit{ .Variety = &variety, .MeshAsset = mesh, .Gpu = gpu } );
    }

    void GrassRenderer::PrepareFrame( const ViewFrame& frame, const MeshRenderer& meshes, const bool rayTracing,
                                      const GrassOcclusion& occlusion, const bool parallelSetup )
    {
        // TURN-CPU-SETUP-1: the frame's grass by stage, one profile row each (inside SceneRenderer's "Setup:
        // Grass plan").
        DESERT_PROFILE_PHASES( grassPhases );
        DESERT_PROFILE_PHASE( grassPhases, "Grass: View volumes" );
        if ( !m_Plan )
            m_Plan = std::make_unique<GrassFramePlan>();
        GrassFramePlan& framePlan = *m_Plan;
        framePlan.Frame           = &frame;
        framePlan.Meshes          = &meshes;
        framePlan.Occlusion       = occlusion;
        framePlan.Parallel        = parallelSetup;
        framePlan.Ready           = false;
        framePlan.Varieties.clear();
        framePlan.Keys.clear();
        const bool testsHzb    = occlusion.Hzb.IsValid();
        // The two volumes (GRASS-VIS-6): the camera's side planes, and the same planes swept along every light
        // whose cascades this frame fitted (UpdateCascades ran before this) for the full list the cascades and
        // the TLAS draw. While they differ the camera keeps a list of its own even with no HZB to test.
        ViewVolumes& volumes = framePlan.Volumes;
        volumes              = ViewVolumes{};
        SidePlanes( frame.ViewProjection, volumes.Camera );
        volumes.List = testsHzb ? CameraList::PlanesAndHzb : CameraList::Planes;
        volumes.TrampleWindow = m_TrampleWindow;
        // GPU-COST-21: the cascade views this frame draws, each with its own list culled by its caster box - the
        // six planes of the matrix it draws with (UpdateCascades fitted it above).
        {
            const MeshRenderer::CascadeCasterBoxes boxes = meshes.CascadeCasterBoxSet();
            volumes.CascadeMask                          = boxes.Live;
            uint32_t list                                = 0;
            for ( uint32_t v = 0; v < kGrassCascadeLists; ++v )
            {
                if ( ( boxes.Live & ( 1u << v ) ) == 0u )
                    continue;
                // The CLOSED box here: the guard band needs its eight corners (BoxCorners), which an open side has
                // not; the list's copy below opens the sun's side (the blades draw pancaked,
                // CascadeCasterFrustum).
                const Core::Frustum box( boxes.ViewProj[v], glm::mat4( 1.0f ) );
                glm::vec4           planes[6];
                for ( uint32_t i = 0; i < 6u; ++i )
                {
                    const Core::Frustum::Plane& plane = box.GetPlane( static_cast<Core::FrustumPlane>( i ) );
                    planes[i]                         = glm::vec4( plane.Normal, plane.Distance );
                }
                // GRASS-SHADOW-1: who sways in this list's cascade, by the rule its caster draws keep
                // (BuildGpuInstancedShadowDraws: the light camera's CasterWindOrigin).
                volumes.CascadeViews[list] = v;
                volumes.CascadeWind[list]  = meshes.CasterWindOrigin( v );
                // GRASS-CULL-HIER-1: the list is culled against its guard box, grown anew only once this frame's box
                // leaves it or the list draws another view (kCascadeGuardTurn).
                CascadeGuard& guard = m_CascadeGuards[list];
                if ( guard.View != v || !BoxInsideGuard( planes, guard.Planes ) )
                {
                    guard.View = v;
                    GuardBox( planes, glm::vec3( volumes.CascadeWind[list] ), guard.Planes );
                }
                std::copy( std::begin( guard.Planes ), std::end( guard.Planes ), volumes.CascadePlanes + list * 6u );
                // Without the sun's side, as Graphic::CascadeCasterFrustum culls a sun cascade's casters: a zero
                // plane (Frustum::Open) holds every blade.
                volumes.CascadePlanes[list * 6u + Core::PLANE_FAR] = glm::vec4( 0.0f );
                ++list;
            }
            // A list no view draws this frame forgets its guard box: the view it draws next grows its own.
            for ( ; list < kGrassCascadeLists; ++list )
                m_CascadeGuards[list].View = kNoCascadeView;
        }
        m_Frame.clear();
        m_FrameSubmits.clear();
        m_FrameCull.clear();
        m_FrameTileFree.clear();
        m_FrameTileBuild.clear();
        DeclareTilePoolBudget();
        // MEM-BUDGET2 D12: a pool its live ranges left under 3/4 of its room packs them now, before this frame's
        // Allocates and before anything reads an Offset (AssignRowBudgets, PlanFrame's PrepareVariety); its next
        // Commit remakes it at the live bytes.
        for ( BufferPool* pool : { &m_InstancesPool, &m_IdsPool, &m_ArgsPool, &m_CandidatesPool, &m_TileWordsPool,
                                   &m_ParamsPool, &m_ChunksPool, &m_SegmentTablesPool, &m_FeedbackPool } )
            pool->Repack();
        m_TileTableImage.clear();
        // GRASS-STABLE, THE DROP STAT: the last frame's records dropped past the row budgets (read-back stats) and
        // tiles dropped for want of a slot, said once a frame when they change - a stat, never a size or a gate.
        if ( m_FrameDropped != m_LoggedDropped )
        {
            if ( m_FrameDropped.Records != 0u || m_FrameDropped.Tiles != 0u )
                LOG_INFO( "[Grass] the view dropped {} records past its row budget ({} rows at this Foliage tier) "
                          "and {} tiles with no free slot: the field's far edge is not drawn",
                          m_FrameDropped.Records, ViewRowBudget( RowBudgetQuality( m_Quality ) ),
                          m_FrameDropped.Tiles );
            m_LoggedDropped = m_FrameDropped;
        }
        // GRASS-GPU-BASES, THE CUT STAT: the last frame's mesh instances GrassCull's FIRSTS found past the view's
        // mesh range (read-back stats), said once when it changes - never a size or a gate.
        if ( m_FrameCut != m_LoggedCut )
        {
            if ( m_FrameCut != 0u )
                LOG_INFO( "[Grass] the view cut {} mesh instances past the visibility buffer's rows", m_FrameCut );
            m_LoggedCut = m_FrameCut;
        }
        m_FrameCut         = 0u;
        m_FrameDropped     = {};
        m_ViewRowsHanded   = false;
        m_ViewCandidatesHanded = false;
        m_Settling         = false;
        m_FrameTested      = testsHzb;
        m_FrameNeutral   = occlusion.Neutral;
        m_FrameTable     = false;
        m_VisibilityRows = 0;
        m_VisibilitySectionFirstRows.clear();
        m_VisibilityMeshRows   = glm::uvec2( 0u );
        m_MeshRowsWanted       = 0u;
        m_MeshSectionsReserved = 0u;
        m_VisibilityMeshSectionRecords.clear();
        m_MeshSectionsRef = RDG::BufferRef{};
        // FPS-GRASS-MESH-SETUP-4: the setup records' graph ref, address and varieties are this frame's or none.
        // A frame that returns below (no queue, no generate / cull program) never reaches CommitBladeSetup, and
        // its graph must not be handed the previous graph's ref (SceneRendererFrameMesh declares a resolve's read
        // of BladeSetupRef) nor AddFrameBladeSetup the previous frame's varieties.
        m_BladeSetupVarieties.clear();
        m_BladeSetupRef     = RDG::BufferRef{};
        m_BladeSetupAddress = 0u;
        m_BladeRayTracing.BeginFrame( rayTracing );
        if ( m_Queue.empty() || !m_Generate || !m_Cull )
            return;

        // FPS-GRASS-PLAN: the varieties the plan task prepares and plans, in field and variety order - each with
        // its mesh (BladeStrip makes a strip on first use), its entry (inserted here: a task never inserts) and
        // its read-back counts. A key the frame already planned is dropped (RepeatedKey): one Prepare a key a
        // frame, so every variety's GPU state is final before any table row or section reads it.
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Pick varieties" );
        m_FrameSnowDepth = std::max( m_SceneRenderer->GetWorldParameterScalar( "SnowDepth" ), 0.0f );
        framePlan.Ready  = true;
        for ( std::size_t f = 0; f < m_Queue.size(); ++f )
        {
            const GrassFieldDraw& field = m_Queue[f];
            if ( !field.Field || field.Field->Words.size() < 8 )
                continue;
            for ( const GrassVarietyDraw& variety : field.Varieties )
            {
                Desert::Mesh* const mesh = DrawableMesh( variety );
                if ( mesh == nullptr )
                    continue;
                if ( RepeatedKey( framePlan.Keys, variety ) )
                    continue;
                VarietyPlan& plan = framePlan.Varieties.emplace_back();
                plan.Variety      = &variety;
                plan.MeshAsset    = mesh;
                plan.Gpu          = &m_Varieties[variety.Key];
                plan.FieldIndex   = f;
                ReadVarietyFeedback( plan );
            }
        }
        AssignRowBudgets( framePlan.Varieties, framePlan.Volumes.List );
    }

    void GrassRenderer::AssignRowBudgets( std::vector<VarietyPlan>& plans, const CameraList list )
    {
        // GRASS-STABLE, THE VIEW'S ROW BUDGET (UE r.Nanite.MaxVisibleClusters: one fixed capacity per view; the
        // design's rejected alternative, sizing by the GPU's count, lagged FramesInFlight frames and cut the field
        // in flight): ViewRowBudget(the Foliage tier) shared by the plan's varieties in proportion to what each
        // one's disc can hold (VarietyRowWeight) - decided here, on the render thread, before any PrepareVariety,
        // from the tier and the set of varieties alone. The rows are ONE range of the instances pool,
        // ViewRowBudget rows, handed out once per (view, tier): a share is a sub-range of it (RowBase, the prefix
        // of the shares before it), so a variety that joins or leaves the plan moves the shares inside it and
        // never grows the pool, and a variety out of the plan holds nothing. LOOK-1208 D3: the budget is paid at
        // most at the authored reach (RowBudgetQuality) - at most kGrassRowsAtAuthoredQuality rows (320 MB), the
        // instances pool's one range, which a storage buffer's 4 GB holds whatever reach the setting asks; the
        // reach is what the rows pay for (below), never the rows what the reach asks.
        const uint32_t viewRows = ViewRowBudget( RowBudgetQuality( m_Quality ) );
        if ( m_ViewRows.Bytes == 0u || m_ViewRowsHeld != viewRows )
        {
            const uint64_t bytes = uint64_t{ viewRows } * sizeof( glm::mat4 );
            m_ViewRowsHanded     = true;
            const bool handed    = m_InstancesPool.Allocate( m_ViewRows, bytes );
            m_ViewRowsHeld       = handed ? viewRows : 0u;
            if ( !handed )
                LOG_ERROR( "[Grass] the view's {} rows ({} bytes) did not fit the instances pool, whose one range "
                           "they are: the paid row budget (RowBudgetQuality) passed a storage buffer's 4 GB",
                           viewRows, bytes );
        }
        // MEM-BUDGET4 D2 (UE Nanite MaxCandidateClusters): the camera list's candidates are the view's too, one
        // record a row, handed out here the first frame the view tests the HZB and kept until its tier changes
        // (a frame without the HZB keeps them, so a flicker of the HZB never remakes the pool); a view that has
        // not tested it at this tier holds a 16-byte stand-in. Allocate of a new size releases the old range
        // first; a variety's are its rows' share (ViewCandidatesOf), so remaking a variety hands nothing out.
        const uint32_t candidateRows =
             list == CameraList::PlanesAndHzb || m_ViewCandidateRows == viewRows ? viewRows : 0u;
        if ( m_ViewCandidates.Bytes == 0u || m_ViewCandidateRows != candidateRows )
        {
            const uint64_t candidateBytes =
                 candidateRows == 0u ? uint64_t{ 16u } : uint64_t{ candidateRows } * kCandidateBytes;
            m_ViewCandidatesHanded = true;
            const bool handed      = m_CandidatesPool.Allocate( m_ViewCandidates, candidateBytes );
            m_ViewCandidateRows    = handed ? candidateRows : 0u;
            if ( !handed )
                LOG_ERROR( "[Grass] the view's {} camera candidates ({} bytes, one a row of the paid row budget, or "
                           "the stand-in of a view without an HZB) did not fit the candidates pool, whose one range "
                           "they are: the paid row budget (RowBudgetQuality) passed a storage buffer's 4 GB",
                           candidateRows, candidateBytes );
        }
        uint64_t weights = 0u;
        for ( VarietyPlan& plan : plans )
        {
            plan.RowBudget = VarietyRowWeight( *plan.Variety, RowBudgetQuality( m_Quality ) );
            weights += plan.RowBudget;
        }
        // LOOK-1208 D3 / GRASS-AA-FINISH D1, THE REACH THE ROWS PAY FOR (GrassDistanceLaw.hpp; Ghost of Tsushima's
        // grass: a fixed instance budget, the reach what it pays for): each variety's share holds the law's kept
        // instances - one per 1e6 / Density cm2 (CellSizeCm) - out to GrassReachForRowBudget's reach, with the
        // dense radius shortened first (the reach costs a logarithm, the dense radius a square). The tighter of
        // all the varieties' reaches is the frame's (GrassTighterReach: one mix of varieties at every distance):
        // its Scale is the frame's CullDistanceScale, its DenseScale / Scale the frame's DenseShare
        // (GrassFramePlan::Quality, which PrepareVariety places the field by through ScaledPlacement), so no
        // variety's law keeps more than its share. The pool never refuses the view: a reach the rows do not pay
        // for is shortened and said once a change.
        // GRASS-AA-FINISH-A-FIX1 / GRASS-REACH-SLOTS D5, THE REACH THE TILE SLOTS PAY FOR: the view pays a second
        // budget - the tile slots, whose bytes the Foliage tier fixes (ViewTileSlotBudget) and whose count
        // (GrassTileLevelSlots, through this view's lens as PrepareVariety draws it, the function each pool is
        // sized by) grows with the dense radius squared and the logarithm of the reach, as the rows do. The rows
        // are paid first, then the slots at the reach the rows paid for (GrassReachForSlotBudget); each shortens
        // the dense radius first and the reach only past kGrassMinDenseShare of it.
        GrassFramePlan& framePlan = *m_Plan;
        const float     asked     = m_Quality.CullDistanceScale;
        const float     lens      = DrawDistanceScale(
             Geometry::LODView{ framePlan.Frame->CameraPosition, framePlan.Frame->Projection } );
        std::vector<GrassTileGrid>& grids = framePlan.TileGrids;
        grids.clear();
        for ( const VarietyPlan& plan : plans )
        {
            if ( plan.RowBudget == 0u )
                continue; // the variety places nothing: it builds no tile
            const GrassPlacement p    = ScaledPlacement( plan.Variety->Placement, m_Quality );
            const float          cell = CellSizeCm( p );
            grids.push_back( GrassTileGrid{ .StartCm = plan.Variety->Placement.StartCullDistance,
                                            .EndCm   = plan.Variety->Placement.EndCullDistance,
                                            .Lens    = lens,
                                            .SideCm  = static_cast<float>( kGrassTileCells ) * cell,
                                            .StrayCm = TileStrayCm( *plan.Variety, p, cell ) } );
        }
        const uint64_t slotBudget = ViewTileSlotBudget( RowBudgetQuality( m_Quality ), grids.size() );
        GrassReach     reach{ asked, asked, false, false };
        uint64_t       askedRows = 0u; // the law's rows at the asked distances, for the log
        uint32_t       base      = 0u; // the shares sum to at most viewRows (each rounds down)
        for ( VarietyPlan& plan : plans )
        {
            const uint64_t weight = plan.RowBudget;
            plan.RowBudget = weights == 0u ? 0u : static_cast<uint32_t>( uint64_t{ viewRows } * weight / weights );
            plan.RowBase   = base;
            base += plan.RowBudget;
            if ( weight == 0u )
                continue; // the variety places nothing
            const GrassPlacement&  authored = plan.Variety->Placement;
            const GrassDistanceLaw law{ .StartCm = authored.StartCullDistance, .EndCm = authored.EndCullDistance };
            const double perCm2 = static_cast<double>( ScaledPlacement( authored, m_Quality ).Density ) * 1.0e-6;
            askedRows += GrassRowsNeeded( law, asked, asked, perCm2 );
            reach = GrassTighterReach(
                 reach, GrassReachForRowBudget( law, asked, perCm2, GrassLawRows( plan.RowBudget ) ) );
        }
        reach = GrassReachForSlotBudget( grids, reach, slotBudget );
        framePlan.Quality                   = m_Quality;
        framePlan.Quality.CullDistanceScale = reach.Scale;
        // The dense radius's share of the reach: 1 when the rows and the slots pay for the whole law at the asked
        // reach; kGrassMinDenseShare when either shortened the reach itself (each holds the dense radius at that
        // share of it, and the tighter of two varieties' reaches keeps it: the other's dense radius is at least
        // that share of the asked reach); else the asked reach with the dense radius both pay for. A reach of 0
        // draws nothing; its share is the least one.
        framePlan.Quality.DenseShare = reach.Scale > 0.0f ? reach.DenseScale / reach.Scale : kGrassMinDenseShare;
        if ( !( framePlan.SaidReach == reach ) )
        {
            // The law's slots at the asked distances, the dense radius unshortened.
            const uint64_t askedSlots = GrassTileSlots( grids, GrassReach{ asked, asked, false, false } );
            if ( reach.Shortened )
            {
                LOG_WARN(
                     "[Grass] the view draws its grass at a cull distance scale of {:.3f} with the dense radius "
                     "at {:.3f} of it, asked {:.3f} (Foliage.GrassCullDistanceScalePercent) through a lens of "
                     "{:.3f}: the asked distances keep {} rows (the view holds {} at this Foliage tier) and {} "
                     "tile slots (the view holds {}, {:.0f} MB), and not even a dense radius of {:.2f} of the "
                     "asked reach fits them",
                     reach.Scale, framePlan.Quality.DenseShare, asked, lens, askedRows, viewRows, askedSlots,
                     slotBudget, static_cast<double>( slotBudget * kGrassTileSlotBytes ) / ( 1024.0 * 1024.0 ),
                     kGrassMinDenseShare );
            }
            else if ( reach.Clamped )
            {
                LOG_INFO( "[Grass] the view draws its grass to the asked reach with the dense radius at {:.3f} of "
                          "the asked one: the distance law keeps {} rows and {} tile slots there, the view holds "
                          "{} and {}",
                          framePlan.Quality.DenseShare, askedRows, askedSlots, viewRows, slotBudget );
            }
            else
            {
                LOG_INFO( "[Grass] the view draws its grass at the asked cull distance scale {:.3f}: the law's {} "
                          "rows and {} tile slots fit the view's {} and {}",
                          asked, askedRows, askedSlots, viewRows, slotBudget );
            }
            framePlan.SaidReach = reach;
        }
        // GRASS-MEM, THE VIEW'S TRACED ROWS (UE r.RayTracing.Culling.Radius: the TLAS takes what its own cull
        // keeps): kGrassTraceRowBudget rows shared by the plan's varieties, decided here with the row budgets.
        // Every variety's near disc first (VarietyTraceNearRows: the disc about the field eye that reaches
        // kGrassTraceNearCells cells past the camera wherever it stands in its tile - a share alone left a sparse
        // variety a disc smaller than the camera's distance from the field eye), then what is left in proportion
        // to the rows each still has outside it. The rows sum to at most kGrassTraceRowBudget; a variety given
        // its whole RowBudget traces its whole list (TraceRadius).
        uint64_t nearRows = 0u;
        uint64_t restRows = 0u;
        for ( VarietyPlan& plan : plans )
        {
            plan.TraceRows =
                 std::min( plan.RowBudget, VarietyTraceNearRows( *plan.Variety, framePlan.Quality ) );
            nearRows += plan.TraceRows;
            restRows += plan.RowBudget - plan.TraceRows;
        }
        if ( nearRows > kGrassTraceRowBudget )
        {
            // The near discs alone pass the budget: each is cut in proportion (its radius falls short of the
            // near disc's), said once per sum.
            if ( m_TraceNearRowsSaid != nearRows )
            {
                m_TraceNearRowsSaid = nearRows;
                LOG_ERROR( "[Grass] the near traced discs of {} varieties hold {} rows, past the view's {} traced "
                           "rows (kGrassTraceRowBudget): each is cut in proportion, so grass next to the camera "
                           "may be absent from the ray-tracing scene",
                           plans.size(), nearRows, kGrassTraceRowBudget );
            }
            for ( VarietyPlan& plan : plans )
            {
                plan.TraceRows =
                     static_cast<uint32_t>( uint64_t{ kGrassTraceRowBudget } * plan.TraceRows / nearRows );
            }
            return;
        }
        const uint64_t spare = kGrassTraceRowBudget - nearRows;
        for ( VarietyPlan& plan : plans )
        {
            const uint64_t rest = plan.RowBudget - plan.TraceRows;
            if ( rest != 0u )
                plan.TraceRows += static_cast<uint32_t>( std::min( rest, spare * rest / restRows ) );
        }
    }

    GrassRenderer::PoolRange GrassRenderer::ViewCandidatesOf( const VarietyGpu& gpu ) const noexcept
    {
        // The rows' share (AssignRowBudgets: SetupFirst = RowBase, the shares sum to at most the view's rows),
        // at kCandidateBytes a row instead of a mat4. A view without candidate rows tests no HZB this frame, so
        // no variety's list is PlanesAndHzb and the stand-in is bound and never touched.
        if ( m_ViewCandidates.Bytes == 0u || gpu.RowBudget == 0u )
            return PoolRange{};
        if ( m_ViewCandidateRows == 0u )
            return m_ViewCandidates;
        return PoolRange{ m_ViewCandidates.Offset + uint64_t{ gpu.SetupFirst } * kCandidateBytes,
                          uint64_t{ gpu.RowBudget } * kCandidateBytes };
    }

    void GrassRenderer::PlanFrame() noexcept
    {
        // FPS-GRASS-PLAN, on the caller's setup task (SceneRenderer "Grass: Plan frame"). It writes the grass's
        // own state only - the planned entries, the list pools' CPU ranges, the visibility rows, the stats
        // marks, the drop stat, m_Settling - and reads the view, the queue, the field words and the mesh renderer's fitted
        // cascades (const; UpdateCascades ran before PrepareFrame). No GPU object, no service, no graph: those are
        // CommitFrame's. The same steps, in the same variety order, whichever thread runs them.
        if ( !m_Plan || !m_Plan->Ready )
            return;
        GrassFramePlan&           framePlan = *m_Plan;
        std::vector<VarietyPlan>& plans     = framePlan.Varieties;
        for ( VarietyPlan& plan : plans )
        {
            const GrassFieldDraw& field    = m_Queue[plan.FieldIndex];
            const auto            revision = static_cast<uint64_t>( field.Field->Revision );
            plan.Prepared = PrepareVariety( *plan.Variety, *plan.MeshAsset, *framePlan.Frame, framePlan.Volumes,
                                            *framePlan.Meshes, revision, plan ) != nullptr;
        }
        // GRASS-GPU-BASES, THE VIEW'S MESH RANGE (UE 5 Nanite: one MaxVisibleClusters range the GPU hands out to
        // the visible clusters): the blades' rows are [0, B); the tabled mesh sections share [B, E), E the least
        // of kGrassVisibilityMaxRows and B + their RowBudget x level-0 rows - GrassCull's FIRSTS gives a drawn
        // instance its level's rows in it and cuts (counts) what passes E (VarietyMeshRows).
        const uint64_t bladeRows = m_VisibilityRows;
        const uint64_t meshEnd =
             std::max( bladeRows, std::min( kGrassVisibilityMaxRows, bladeRows + m_MeshRowsWanted ) );
        m_VisibilityMeshRows = glm::uvec2( static_cast<uint32_t>( bladeRows ), static_cast<uint32_t>( meshEnd ) );
        m_VisibilityRows     = meshEnd;
        // RISK 9 (UE ParallelFor MinBatchSize / FParallelMeshDrawCommandPass): the plans in contiguous slices, one
        // task each (a TaskGroup inside a task: its Join runs the unstarted slices here), never under
        // kMinGrassPlansPerTask plans a slice. Each plan is written by exactly one task, in variety order.
        Common::TaskGroup tasks( framePlan.Parallel );
        tasks.LaunchSlices( "Grass variety: Plan", plans.size(), kMinGrassPlansPerTask,
                            [this, &plans]( const std::size_t first, const std::size_t last ) noexcept
                            {
                                for ( std::size_t i = first; i < last; ++i )
                                    if ( plans[i].Prepared )
                                        PlanVariety( plans[i] );
                            } );
        tasks.Join();
    }

    void GrassRenderer::CommitFrame( RDG::Builder& graph, MeshRenderer& meshes )
    {
        // FPS-GRASS-PLAN, render thread after the plan task's join: the field buffers, the varieties' GPU objects
        // and applies in variety order, then the pools, the variety table, the sections and the passes.
        if ( !m_Plan || !m_Plan->Ready )
            return;
        GrassFramePlan& framePlan       = *m_Plan;
        framePlan.Ready                 = false;
        const ViewFrame&      frame     = *framePlan.Frame;
        const ViewVolumes&    volumes   = framePlan.Volumes;
        const GrassOcclusion& occlusion = framePlan.Occlusion;
        const bool            testsHzb  = m_FrameTested;
        DESERT_PROFILE_PHASES( grassPhases );
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Field buffers" );
        framePlan.FieldReady.assign( m_Queue.size(), uint8_t{ 0u } );
        for ( std::size_t f = 0; f < m_Queue.size(); ++f )
        {
            const GrassFieldDraw& field = m_Queue[f];
            if ( !field.Field || field.Field->Words.size() < 8 )
                continue;
            FieldGpu& fieldGpu = m_Fields[field.Root];
            if ( !fieldGpu.Buffer || fieldGpu.Revision != field.Field->Revision )
            {
                const auto bytes = static_cast<uint32_t>( field.Field->Words.size() * sizeof( uint32_t ) );
                fieldGpu.Buffer  = ShaderResources::StorageBuffer::Create( "GrassField", bytes, 0, true );
                if ( const auto wrote = fieldGpu.Buffer->SetData( field.Field->Words.data(), bytes );
                     !wrote.IsSuccess() )
                {
                    LOG_ERROR( "[Grass] the landscape's grass field was not uploaded: {}", wrote.GetError() );
                    fieldGpu.Buffer.reset();
                    continue;
                }
                fieldGpu.Revision = field.Field->Revision;
            }
            if ( const auto imported = Renderer::ImportBuffer( fieldGpu.Buffer, fieldGpu.Import ); !imported )
            {
                LOG_ERROR( "[Grass] the grass field is not in the frame graph: {}", imported.GetError() );
                continue;
            }
            fieldGpu.Ref = graph.RegisterExternal( fieldGpu.Import, "GrassField" );
            framePlan.FieldReady[f] = 1u;
        }

        // FPS-GRASS-RESOLVE-2: the view's blade setup records, sized by the plan's raster-stream rows (final after
        // the plan's join), before CommitVarietyObjects flags them in every blade shape (Lists.y = 1; the cells
        // bind the records). Without them Lists.y is 0 and the resolve draws no blade pixel: logged, not hidden.
        if ( const auto setup = CommitBladeSetup( graph ); !setup )
            LOG_ERROR( "[Grass] the blade setup records were not made: {}", setup.GetError() );

        // RENDER-PARALLEL-SETUP: the planned varieties' serial half after their plans, in variety order: the GPU
        // objects PrepareVariety decided on, every variety's words of the shared tile feedback before any reads
        // them (CPU-GRASS-POOL-2: a remade feedback makes every pool anew, so it is not remade between two
        // varieties' tile updates), then the applies. Every shared write keeps the variety order:
        // RenderPipeline.ParallelSetup 0, 1 make the same frame.
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Apply varieties" );
        std::vector<VarietyPlan>& planned = framePlan.Varieties;
        for ( VarietyPlan& plan : planned )
            plan.Prepared =
                 plan.Prepared && framePlan.FieldReady[plan.FieldIndex] != 0u && CommitVarietyObjects( plan );
        for ( VarietyPlan& plan : planned )
            if ( plan.Prepared && !EnsureTileFeedback( *plan.Gpu ) )
                break;
        for ( VarietyPlan& plan : planned )
        {
            if ( !plan.Prepared )
                continue;
            const GrassFieldDraw& field = m_Queue[plan.FieldIndex];
            ApplyPlanned( plan, m_Fields[field.Root], field, frame );
        }

        // CPU-GRASS-POOL-8 (UE GPUScene: each pool committed and registered once a frame, after every upload was
        // gathered): every field's varieties applied, so every Allocate of the frame ran - the list, candidate
        // and law pools are committed once, the (re)built records uploaded and the list refs set, before any
        // section or pass names them.
        if ( const Common::BoolResultStr committed = CommitListPools( graph ); !committed )
        {
            LOG_ERROR( "[Grass] the varieties' rows, lists and records are not in the frame graph; no grass is "
                       "generated, culled or drawn this frame: {}",
                       committed.GetError() );
            for ( VarietyGpu* gpu : m_Frame )
                gpu->TilePoolMade = false; // a pool the skipped Init pass was to write is made anew
            m_Frame.clear();
            m_FrameSubmits.clear();
            m_FrameCull.clear();
            m_FrameTileFree.clear();
            m_FrameTileBuild.clear();
        }
        // CPU-GRASS-POOL-2: the shared tile buffers, once for every variety: the segments no pool took back this
        // frame released, the held ones imported (every cull reads them), the tile table written and imported.
        TrimTileSegments();
        if ( !m_Frame.empty() && !ImportTileSegments( graph ) )
        {
            for ( VarietyGpu* gpu : m_FrameTileFree )
                gpu->TilePoolMade = false;
            for ( VarietyGpu* gpu : m_FrameTileBuild )
                gpu->TilePoolMade = false;
            m_FrameTileFree.clear();
            m_FrameTileBuild.clear();
            m_FrameCull.clear();
        }
        // CPU-GRASS-POOL-7: every variety applied - the params, chunks, segment tables and feedback pools, once.
        if ( const Common::BoolResultStr committed = CommitVarietyPools( graph ); !committed )
        {
            LOG_ERROR( "[Grass] the varieties' params, chunks, segment tables or feedback are not in the frame "
                       "graph; no grass is generated or culled this frame: {}",
                       committed.GetError() );
            m_FrameCull.clear();
            m_FrameTileFree.clear();
            m_FrameTileBuild.clear();
            for ( VarietyGpu* gpu : m_Frame )
                gpu->TilePoolMade = false; // a pool the skipped Init pass was to write is made anew
        }
        CommitTileWords( graph ); // a failure is logged and runs no tile pass (both tile lists emptied)
        CommitTileTable( graph ); // a failure is logged and runs no tile pass (m_FrameTileBuild empty)
        // GRASS-TILE-1: the varieties that built tiles (a turning camera builds none; it only re-culls).
        DrawCounter::RecordGrassGenerated( static_cast<uint32_t>( m_FrameTileBuild.size() ) );
        if ( m_Frame.empty() )
            return;

        // A frame whose varieties all keep their inputs generates nothing: the instances, their kept counts and
        // the draw records GrassCull left stay in their persistent buffers (VarietyGpu::GenerateKey).
        // GRASS-CULL-2 (UE GPUScene / InstanceCulling: one table describes every primitive's instances, so a pass over
        // all of them binds the table and dispatches once): every pass but the generation itself records ONE binding
        // block and ONE dispatch for all its varieties, whose buffers it reads and writes by device address through
        // this frame's variety table (WriteVarietyTable). Each still declares every variety buffer it reads or writes
        // (PassBuilder::Read / Write): the graph places the barriers by them.
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Variety table" );
        const auto cullRows = static_cast<uint32_t>( m_FrameCull.size() );
        if ( cullRows != 0u )
        {
            if ( const Common::BoolResultStr table = WriteVarietyTable( graph, volumes, occlusion ); !table )
            {
                LOG_ERROR( "[Grass] the variety table was not written; no grass is generated or culled this frame: {}",
                           table.GetError() );
            }
            else
            {
                m_FrameTable = true;
            }
        }
        // FPS-DEVLOST11, BUILD -> TABLE -> SECTIONS (UE: a primitive's draw data is one immutable snapshot a frame,
        // its consumers read only that): every variety was prepared and applied once (one key, one Prepare a frame),
        // so its GPU state is final; the table holds its row; only then are its sections handed to MeshRenderer. A
        // frame whose table was not written hands none - a section would draw lists no row of this frame culled.
        if ( !m_FrameTable )
            m_FrameSubmits.clear();
        for ( const FrameSubmit& submit : m_FrameSubmits )
        {
            const GrassVarietyDraw& variety = *submit.Variety;
            Desert::Mesh* const     mesh    = submit.MeshAsset;
            VarietyGpu* const       gpu     = submit.Gpu;
            DESERT_PROFILE_PHASES( varietyPhases );
            DESERT_PROFILE_PHASE( varietyPhases, "Grass variety: Sections" );
            // RENDER-CPU-COST-2: the rows are built into scratch kept across varieties and frames (no
            // allocation once grown) and handed to the mesh renderer by move, so no buffer handle is
            // copied twice.
            thread_local std::vector<MeshRenderer::GpuInstancedRenderData> t_Sections;
            std::vector<MeshRenderer::GpuInstancedRenderData>&             sections = t_Sections;
            sections.clear();
            sections.reserve( variety.Sections.size() );
            // GRASS-VIS-MESH-1: a mesh section's rows (null: the prepass pair this frame) and the mesh its
            // visibility resolve's full-screen triangle draws (a blade strip: its first three indices are
            // 0, 1, 2). Without a resident strip no mesh section leaves the pair: the resolve would draw
            // the grass mesh's own first triangle, not the screen.
            Desert::Mesh* resolveMesh = variety.Blade ? nullptr : BladeStrip( 1u );
            if ( resolveMesh != nullptr && !resolveMesh->GetGeometry().IsResident() )
                resolveMesh = nullptr;
            gpu->BinSlots     = 0u;
            gpu->BinCastSlots = 0u;
            // FPS-GRASS-RESOLVE-2: a blade variety the camera draws gets its blades' setup records
            // (AddFrameBladeSetup), at the raster's draw row's wind (MeshRendererGpuInstanced:
            // PackViewInstanceWind, PrevInstanceOffset 0 for grass).
            // FPS-GRASS-MESH-SETUP: a mesh variety whose sections may leave for the visibility buffer (a resident
            // resolve strip) gets its drawn instances' setup records the same way ("Grass: Mesh Setup").
            if ( ( variety.Blade || resolveMesh != nullptr ) && gpu->CameraArgs.Bytes > 0u )
                m_BladeSetupVarieties.push_back( { gpu, PackViewInstanceWind( variety.Wind ),
                                                   static_cast<uint32_t>( variety.Sections.size() ),
                                                   !variety.Blade } );
            for ( uint32_t s = 0; s < variety.Sections.size(); ++s )
            {
                std::shared_ptr<ShaderResources::StorageBuffer> meshRows;
                if ( resolveMesh != nullptr && s < gpu->MeshVisibility.size() )
                    meshRows = gpu->MeshVisibility[s];
                sections.push_back(
                     { .Mesh            = mesh,
                       .Path            = variety.Blade ? MeshVertexPath::GrassBlade : MeshVertexPath::Instanced,
                       .Material        = variety.Sections[s].Material,
                       .HiddenSubmeshes = variety.Sections[s].HiddenSubmeshes,
                       .CastShadows     = variety.Placement.CastDynamicShadow,
                       .Wind            = variety.Wind,
                       .Instances       = m_InstancesPool.Buffer(),
                       .CameraIds       = m_IdsPool.Buffer(),
                       .BladeShape      = gpu->Shape,
                       .MeshVisibility  = meshRows,
                       // FPS-GRASS-BLADE-SETUP-BIND: a blade section's raster and resolve bind them too.
                       .SetupRecords     = variety.Blade || meshRows != nullptr ? m_BladeSetup : nullptr,
                       .ResolveMesh      = resolveMesh,
                       .Refs             = &gpu->Refs,
                       .CameraRefs       = &gpu->CameraRefs,
                       .PostRefs         = testsHzb ? &gpu->PostRefs : nullptr,
                       .CascadeIds       = m_IdsPool.Buffer(),
                       .FullIds          = m_IdsPool.Buffer(),
                       .CascadeRefs      = gpu->CascadeMask != 0u ? &gpu->CascadeRefs : nullptr,
                       .CascadeMask      = gpu->CascadeMask,
                       .CascadeArgBytes  = gpu->CascadeArgWords * 4u,
                       .CascadeRestShift = gpu->CascadeRestShift,
                       // GRASS-MEM: the TLAS takes the traced list - the records inside the ray-tracing cull
                       // radius, at most the variety's share of the view's traced rows - never the raster's
                       // RowBudget.
                       .TraceRefs        = &gpu->TraceRefs,
                       .TraceRows        = gpu->TraceRows,
                       .Levels           = variety.Blade ? 1u : gpu->Buckets,
                       .PrepassBuckets   = gpu->PrepassBuckets,
                       .ShadowLod        = gpu->ShadowLod,
                       .Key              = gpu->Index * 64u + s,
                       // The grass stands still but for the wind: a cached cascade keeps its rest pose.
                       .Still = MeshRenderer::GpuInstancedRenderData::StillInstances{
                            .Generation = gpu->Generation, .Reach = gpu->Reach } } );
                // RENDER-JOB-CPU-4, GRASS-SHADOW-BINS-1
                sections.back().DrawBins = { &m_DrawBins[0], &m_DrawBins[1], &m_DrawBins[2] };
                // The section's slots of one bin list: what AddDrawGather sizes the tables by.
                const uint32_t binSlots = MeshRenderer::DrawBinSlots( sections.back() );
                gpu->BinSlots += binSlots;
                if ( sections.back().CastShadows )
                    gpu->BinCastSlots += binSlots;
            }
            // A Blade variety's levels in the view's TLAS: one shared BLAS per level, built from the shape
            // (GrassBladeRayTracing.hpp). A level a Masked section draws runs the alpha test, as MasksOf
            // rules for a mesh (RayTracingGather.cpp). RT-PRESS-LAZY: its pressed BLASes only while the view's
            // field holds a press (the trample window the TLAS rows read, AddFrameDeformationField).
            if ( variety.Blade && m_BladeRayTracing.IsRequired() )
            {
                uint64_t nonOpaque = 0;
                for ( const MeshRenderer::GpuInstancedRenderData& section : sections )
                    if ( MeshRenderer::ShadingOf( section ).Masked )
                        nonOpaque |= ~section.HiddenSubmeshes;
                const auto blas = m_BladeRayTracing.PrepareVariety( graph, variety.Key, *mesh, gpu->ShapeData,
                                                                    nonOpaque, HoldsPress( m_TrampleWindow ) );
                if ( blas )
                    for ( MeshRenderer::GpuInstancedRenderData& section : sections )
                    {
                        section.BladeGeometry = blas.GetValue();
                        section.BladeSize     = gpu->ShapeData.Blade.Size;
                        section.BladeBend     = gpu->ShapeData.Blade.Bend;
                    }
                else
                    LOG_ERROR(
                         "[Grass] a blade variety is not in the view's TLAS; rays miss it this frame: {}",
                         blas.GetError() );
            }
            for ( MeshRenderer::GpuInstancedRenderData& section : sections )
                meshes.SubmitGpuInstanced( std::move( section ) );
            sections.clear();
        }
        m_FrameSubmits.clear();

        // GRASS-TILE-1, THE TILE PASSES (GrassGenerate.shader): every variety's binding block is the same; the
        // builds write the pool, its words and the chunks (GRASS-VIEW-LAW-1).
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Tile + cull passes" );
        const auto bindGenerate = [this]( RDG::PassBuilder& pass, const VarietyGpu& gpu )
        {
            const RDG::Access pool = RDG::Access::StorageWrite;
            pass.Bindings( m_GenerateLayout.Get( m_Generate->GetSpecification().Shader ),
                           Renderer::GetPipelineRouteFill( *m_Generate ) )
                 .Storage( GrassGenerateShaderParameters::Field, gpu.FieldRef, RDG::Access::StorageRead )
                 .Storage( GrassGenerateShaderParameters::Params, m_ParamsPool.Ref(), RDG::Access::StorageRead )
                 .Storage( GrassGenerateShaderParameters::TilePool, m_SegmentTablesPool.Ref(),
                           RDG::Access::StorageRead )
                 .Storage( GrassGenerateShaderParameters::TileWords, m_TileWordsPool.Ref(), pool )
                 .Storage( GrassGenerateShaderParameters::Tiles, m_TileTableRef, RDG::Access::StorageRead )
                 .Storage( GrassGenerateShaderParameters::TileFeedback, m_TileFeedbackRef, pool )
                 .Storage( GrassGenerateShaderParameters::Chunks, m_ChunksPool.Ref(), pool )
                 .PushConstants<ShaderPush::GrassGenerate>();
        };
        // One dispatch per variety of @p list, with the push and the groups @p shape gives it (no groups: none).
        const auto dispatchTiles = [this]( RDG::PassContext& context, const std::vector<VarietyGpu*>& list,
                                           const auto& shape ) -> Common::BoolResultStr
        {
            for ( uint32_t i = 0; i < list.size(); ++i )
            {
                const auto [push, groups] = shape( *list[i] );
                if ( groups.x == 0u || groups.y == 0u || groups.z == 0u )
                    continue;
                RDG::PassBindings bindings( context, context.GetBindingBlock( i ) );
                bindings.PushConstants( push );
                if ( auto dispatched =
                          Renderer::DispatchCompute( bindings, *m_Generate, groups.x, groups.y, groups.z );
                     !dispatched )
                    return dispatched;
            }
            return BOOLSUCCESS;
        };

        // THE TILE BUILDS (UE FAsyncGrassBuilder per component, grass.MaxCreatePerFrame): a new pool initialised
        // or the freed tiles' pages returned, then the built tiles' candidates counted, their pages handed out and
        // their records written. A frame that only turns the camera adds none of these passes.
        if ( !m_FrameTileFree.empty() )
        {
            const auto freeShape = []( const VarietyGpu& gpu )
            {
                if ( gpu.PoolFresh )
                {
                    const uint32_t threads = std::max( gpu.TilePages, gpu.TileSlots * kGrassTileHeaderWords );
                    return std::pair{ ShaderPush::GrassGenerate{ glm::uvec4( kGrassTileModeInit, gpu.TileTableBase,
                                                                     gpu.TileSlots, gpu.TilePages ),
                                                         glm::uvec4( gpu.TileRoom, 0u, 0u, 0u ), TileBase( gpu ),
                                                         TileRanges( gpu ) },
                                      glm::uvec3( ( threads + 63u ) / 64u, 1u, 1u ) };
                }
                // GRASS-VRAM-BUDGET-1: the Free pass also pushes a grown pool's new pages on the stack.
                const uint32_t          grown = gpu.TilePages - gpu.TileGrowFrom;
                const ShaderPush::GrassGenerate push{
                     glm::uvec4( kGrassTileModeFree, gpu.TileTableBase + 1u, gpu.TileFrees, gpu.TilePages ),
                     glm::uvec4( gpu.TileRoom, gpu.TileGrowFrom, grown, 0u ), TileBase( gpu ), TileRanges( gpu ) };
                const uint32_t          threads = std::max( gpu.TileFrees, grown );
                return std::pair{ push, glm::uvec3( ( threads + 63u ) / 64u, 1u, 1u ) };
            };
            graph.AddPass(
                 "Grass: Generate Free", RDG::PassFlags::Compute,
                 [this, bindGenerate]( RDG::PassBuilder& pass )
                 {
                     for ( const VarietyGpu* gpu : m_FrameTileFree )
                         bindGenerate( pass, *gpu );
                     // GRASS-VRAM-BUDGET-1: the builds write the records through the segment tables.
                     DeclareTileSegments( pass, RDG::Access::StorageWrite );
                 },
                 [this, dispatchTiles, freeShape]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return dispatchTiles( context, m_FrameTileFree, freeShape ); } );
        }
        if ( !m_FrameTileBuild.empty() )
        {
            for ( const auto& [name, mode] : { std::pair{ "Grass: Generate Count", kGrassTileModeCount },
                                               std::pair{ "Grass: Generate Allocate", kGrassTileModeAllocate },
                                               std::pair{ "Grass: Generate Write", kGrassTileModeWrite } } )
            {
                const uint32_t tileMode   = mode;
                const auto     buildShape = [tileMode]( const VarietyGpu& gpu )
                {
                    const ShaderPush::GrassGenerate push{ glm::uvec4( tileMode, gpu.TileTableBase + 1u + gpu.TileFrees,
                                                              gpu.TileBuilds, gpu.TilePages ),
                                                  glm::uvec4( gpu.TileRoom, 0u, 0u, 0u ), TileBase( gpu ),
                                                  TileRanges( gpu ) };
                    if ( tileMode == kGrassTileModeAllocate )
                        return std::pair{ push, glm::uvec3( ( gpu.TileBuilds + 63u ) / 64u, 1u, 1u ) };
                    // One thread per cell: a tile's cells in thread groups, one tile per z.
                    constexpr uint32_t blocks = kGrassTileCells / kGrassGroupSize;
                    return std::pair{ push, glm::uvec3( blocks, blocks, gpu.TileBuilds ) };
                };
                graph.AddPass(
                     name, RDG::PassFlags::Compute,
                     [this, bindGenerate]( RDG::PassBuilder& pass )
                     {
                         for ( const VarietyGpu* gpu : m_FrameTileBuild )
                             bindGenerate( pass, *gpu );
                         DeclareTileSegments( pass, RDG::Access::StorageWrite );
                     },
                     [this, dispatchTiles, buildShape]( RDG::PassContext& context ) -> Common::BoolResultStr
                     { return dispatchTiles( context, m_FrameTileBuild, buildShape ); } );
            }
        }

        // THE CAMERA CULL (GRASS-VIS-24; UE: the instance cull of every frame over instances built once), one
        // dispatch over every culled variety (GrassCull.shader). GRASS-CULL-HIER-1, two levels in one pass (UE
        // InstanceCulling / Nanite: a node's bound is culled by its group of lanes, which then cull its elements):
        // the rows' groups from their chunks, then one subgroup per chunk - the cascades' boxes, the camera's
        // planes and last frame's HZB against the chunk's box, then a lane per instance of a chunk a view met into
        // the camera's list and the cascades' - then the records, phase words and phase 2's groups. Its cost
        // follows the chunks and the instances the views can take, not the field. GRASS-CULL-COST-4 (UE foliage
        // culling): the two levels are two dispatches - the chunk pass appends the chunks a view met to the met
        // chunks' list and grows its indirect dispatch, the instance pass runs one group per met chunk, a lane per
        // record. FPS-GRASS-CULL-2: the instance pass folded back into the chunk pass, so no list of met chunks or
        // work items is written and read back, and the async chain is the tile pass and the cull. FPS-GRASS-CULL:
        // the cull runs a workgroup per chunk of the tiles the tile pass kept and a lane per record (GrassCull
        // CameraCull), the chunk's tests uniform across the group - no subgroup loops over many chunks' records.
        if ( m_FrameTable && cullRows != 0u )
        {
            RDG::BufferDesc dispatchDesc;
            dispatchDesc.Bytes = ( kCullDispatchHeader + cullRows ) * sizeof( glm::uvec4 );
            m_FrameDispatch    = graph.CreateBuffer( dispatchDesc, "GrassCullDispatch" );
            uint64_t chunkRoom = 0u;
            for ( const VarietyGpu* gpu : m_FrameCull )
                chunkRoom += gpu->ChunkRoom;
            // FPS-GRASS-CULL-GPU2: room for every culled row's tile slots (a slot's kGrassTileClusters chunks).
            const uint64_t tileSlots = chunkRoom / kGrassTileClusters + m_FrameCull.size();
            const uint64_t tileRoom  = std::min( tileSlots, kTileRoomLimit );
            RDG::BufferDesc tilesDesc;
            tilesDesc.Bytes = kTileHeaderBytes + std::max( tileRoom, uint64_t( 1u ) ) * kTileEntryBytes;
            m_FrameTiles    = graph.CreateBuffer( tilesDesc, "GrassCullTiles" );
            // FPS-GRASS-SETUP-FUSE: the rows, camera block and field the appending threads write setup records from.
            WriteCullSetup( graph, frame, meshes );
            const RDG::TextureRef hzb = testsHzb ? occlusion.Hzb : occlusion.Neutral;
            ShaderPush::GrassCull         layOut;
            layOut.HzbViewProjection = occlusion.PrevViewProjection;
            // Hzb.z = 0: the camera cull tests the camera's planes alone.
            layOut.Hzb  = testsHzb ? glm::uvec4( occlusion.Extent, kCullModeCameraTiles )
                                   : glm::uvec4( 0u, 0u, 0u, kCullModeCameraTiles );
            // Rows.y: CullTiles' room for tiles (FPS-GRASS-CULL-GPU2).
            layOut.Rows = glm::uvec4( cullRows, static_cast<uint32_t>( tileRoom ), 0u, 0u );
            ShaderPush::GrassCull tiles = layOut;
            ShaderPush::GrassCull cull  = layOut;
            cull.Hzb.w                  = kCullModeCameraCull;
            // GPU-HZB-SPD (UE InstanceCulling on the async pipe): the tiles, the cull (whose last group finalizes)
            // and the gathers below request async compute; the graph forks after the tile builds' last write
            // and joins before the first pass that reads the lists (CullPassFlags).
            const RDG::PassFlags cullFlags = CullPassFlags();
            // FPS-GRASS-CULL-COST, NO DISPATCH PASS (UE InstanceCulling: the node pass's dispatch and the lists'
            // counters come from the CPU's per-frame upload, not a one-group GPU pass): the tile pass's layout - each
            // row's tile slots (its chunk room over kGrassTileClusters chunks a slot, the rows' TileCount bound; the
            // pass's lanes past a row's own count, or of a row whose camera holds, meet nothing), kTileSlotsPerGroup
            // a group, laid end to end in row order - its indirect command (one group at least: the first restarts
            // the rows, GrassCull RestartRows) and phase 2's command zeroed (mode 1's groups count themselves done
            // on its w), and the tiles' header emptied: uploads of the graph's head batch, before
            // the async fork, instead of a serial pass of the async chain.
            {
                constexpr uint32_t kTileSlotsPerGroup = 64u; // GrassCull.shader kTileSlotsPerGroup (its LocalSize)
                constexpr uint32_t kCullGroupsX       = 65535u; // GrassCull.shader kCullGroupsX
                std::vector<glm::uvec4> dispatchWords( kCullDispatchHeader + cullRows, glm::uvec4( 0u ) );
                uint64_t groups = 0u;
                for ( uint32_t r = 0; r < cullRows; ++r )
                {
                    dispatchWords[kCullDispatchHeader + r].x = static_cast<uint32_t>( groups );
                    const uint64_t slots = ( uint64_t( m_FrameCull[r]->ChunkRoom ) + kGrassTileClusters - 1u ) /
                                           kGrassTileClusters;
                    groups += ( slots + kTileSlotsPerGroup - 1u ) / kTileSlotsPerGroup;
                }
                // GrassCull CullGroups: one row of up to kCullGroupsX groups, past it as few rows as fit (a row's
                // chunk room is 32-bit, so its groups are below 2^22 and their sum stays far below 65535 squared).
                const uint64_t rowsY = std::max<uint64_t>( 1u, ( groups + kCullGroupsX - 1u ) / kCullGroupsX );
                const uint64_t x     = std::max<uint64_t>( 1u, ( groups + rowsY - 1u ) / rowsY );
                dispatchWords[0] = glm::uvec4( static_cast<uint32_t>( x ), static_cast<uint32_t>( rowsY ), 1u,
                                               static_cast<uint32_t>( groups ) );
                graph.QueueBufferUpload( m_FrameDispatch, std::as_bytes( std::span( dispatchWords ) ) );
                // GrassCull CullTiles' TileCommand: mode 1's dispatch from one group (FPS-GRASS-CULL-2: its last
                // group finalizes, so it runs with no tile too), no tile.
                static constexpr std::array<uint32_t, 4> kTileHeader{ 1u, 1u, 1u, 0u };
                static_assert( sizeof( kTileHeader ) == kTileHeaderBytes );
                graph.QueueStaticBufferUpload( m_FrameTiles, std::as_bytes( std::span( kTileHeader ) ) );
            }

            graph.AddPass(
                 "Grass: Camera Cull Tiles", cullFlags,
                 [this, hzb]( RDG::PassBuilder& pass )
                 {
                     // FPS-GRASS-CULL-GPU2, the tile pass (UE InstanceCulling's node pass): every culled row's
                     // tile slots' nodes against the views; it appends the slots that may meet one. Its first group
                     // restarts the rows (FPS-GRASS-CULL-COST, GrassCull RestartRows): the law's slots (Chunks'
                     // header) and the full list's counts.
                     BindCull( pass, hzb, RDG::Access::StorageRead, RDG::Access::StorageWrite, RDG::Access::StorageRead );
                     pass.Read( m_FrameDispatch, RDG::Access::IndirectArgs );
                     pass.Write( m_ChunksPool.Ref(), RDG::Access::StorageWrite ); // the tiles' nodes, the law's slots
                     pass.Read( m_ParamsPool.Ref(), RDG::Access::StorageRead );
                     for ( const VarietyGpu* gpu : m_FrameCull )
                         pass.Write( gpu->Refs.Args, RDG::Access::StorageWrite ); // the full list's counts reset
                 },
                 [this, tiles,
                  dispatchBuffer = m_FrameDispatch]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     // GrassCull kTileSlotsPerGroup tile slots of a row per group: the groups uploaded above.
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( tiles );
                     return Renderer::DispatchComputeIndirect( bindings, *m_Cull, dispatchBuffer, 0u );
                 } );

            // The chunk pass over the tile pass's tiles: the law, the chunks' views and (FPS-GRASS-CULL-2) the met
            // chunks' records. GRASS-GPU-BASES (UE 5 InstanceCulling: count, prefix, write): mode 1 counts the
            // records into the lists' buckets and its last group lays the buckets' firsts out (FIRSTS); mode 8, the
            // same tiles again, appends them at those firsts and its last group runs the camera cull's finalize
            // (FPS-GRASS-CULL-COST, GrassCull CameraCullGroup) - the camera's and the full list's records, the
            // cascades' lists, Feedback, phase 2's dispatch and the mesh sections' rows of the view's mesh range
            // (GrassMeshSectionRows, the setup records) - so no pass follows them on the async chain. Both
            // declare the same bindings.
            const auto declareCameraCull = [this, hzb]( RDG::PassBuilder& pass )
            {
                BindCull( pass, hzb, RDG::Access::StorageWrite, RDG::Access::StorageRead, RDG::Access::StorageWrite );
                pass.Read( m_FrameTiles, RDG::Access::IndirectArgs );
                // FPS-ARCH-GRASSROWS: every variety's law rows (LawChunk writes them, the instance cull reads them by
                // id), one pool.
                pass.Write( m_InstancesPool.Ref(), RDG::Access::StorageWrite );
                pass.Write( m_CandidatesPool.Ref(), RDG::Access::StorageWrite );
                // The view law's records: every held segment, declared once (CPU-GRASS-POOL-2).
                DeclareTileSegments( pass, RDG::Access::StorageRead );
                // GRASS-GPU-BASES: the view's mesh section list (VarietyMeshSections' address), read by FIRSTS.
                if ( m_MeshSectionsRef.IsValid() )
                    pass.Read( m_MeshSectionsRef, RDG::Access::StorageRead );
                for ( const VarietyGpu* gpu : m_FrameCull )
                {
                    pass.Write( m_ChunksPool.Ref(), RDG::Access::StorageWrite ); // the law words (LawChunk)
                    pass.Read( m_SegmentTablesPool.Ref(), RDG::Access::StorageRead );
                    pass.Read( m_ParamsPool.Ref(), RDG::Access::StorageRead );
                    pass.Read( gpu->FieldRef, RDG::Access::StorageRead );
                    pass.Write( gpu->Refs.Ids, RDG::Access::StorageWrite );  // the full list
                    pass.Write( gpu->Refs.Args, RDG::Access::StorageWrite ); // the law's bucket table, its counts
                    pass.Write( gpu->CameraRefs.Ids, RDG::Access::StorageWrite );
                    pass.Write( gpu->CameraRefs.Args, RDG::Access::StorageWrite );
                    pass.Write( gpu->CascadeRefs.Ids, RDG::Access::StorageWrite );
                    pass.Write( gpu->CascadeRefs.Args, RDG::Access::StorageWrite );
                    pass.Write( m_FeedbackPool.Ref(), RDG::Access::StorageWrite ); // the finalize's counts
                }
            };
            // GrassCull kChunkGroupsPerTile groups per tile: the dispatch the tile pass grew (TileCommand, one group
            // at least), both modes.
            const auto dispatchCameraCull = [this, tilesBuffer = m_FrameTiles]( const ShaderPush::GrassCull& push )
            {
                return [this, push, tilesBuffer]( RDG::PassContext& context ) -> Common::BoolResultStr
                {
                    RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                    bindings.PushConstants( push );
                    return Renderer::DispatchComputeIndirect( bindings, *m_Cull, tilesBuffer, 0u );
                };
            };
            ShaderPush::GrassCull append = cull;
            append.Hzb.w                 = kCullModeCameraAppend;
            graph.AddPass( "Grass: Camera Cull", cullFlags, declareCameraCull, dispatchCameraCull( cull ) );
            graph.AddPass( "Grass: Camera Cull Append", cullFlags, declareCameraCull, dispatchCameraCull( append ) );

            // FPS-GRASS-SETUP-FUSE, THE HELD LISTS' SETUP (GrassCull mode 7): a row whose camera list holds
            // (kRowCameraHeld) had no thread append to it this frame, but the wind moved - a thread per drawn slot,
            // laid out by the finalize; no such pass while no row holds.
            if ( m_FrameCameraHeld )
            {
                ShaderPush::GrassCull held = layOut;
                held.Hzb.w                 = kCullModeHeldSetup;
                graph.AddPass(
                     "Grass: Held Blade Setup", cullFlags,
                     [this, hzb]( RDG::PassBuilder& pass )
                     {
                         BindCull( pass, hzb, RDG::Access::StorageRead, RDG::Access::StorageRead,
                                   RDG::Access::StorageWrite );
                         pass.Read( m_FrameDispatch, RDG::Access::IndirectArgs );
                         pass.Read( m_InstancesPool.Ref(), RDG::Access::StorageRead );
                         pass.Read( m_IdsPool.Ref(), RDG::Access::StorageRead );
                         pass.Read( m_ArgsPool.Ref(), RDG::Access::StorageRead );
                     },
                     [this, held, dispatchBuffer = m_FrameDispatch]( RDG::PassContext& context ) -> Common::BoolResultStr
                     {
                         RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                         bindings.PushConstants( held );
                         return Renderer::DispatchComputeIndirect( bindings, *m_Cull, dispatchBuffer,
                                                                   kHeldSetupDispatchOffset );
                     } );
            }

            // RENDER-JOB-CPU-4: the first phase's compacted bins, gathered from the records just finalized.
            if ( const Common::BoolResultStr gathered = AddDrawGather( graph, kGpuDrawBinCameraPhase ); !gathered )
                LOG_ERROR( "[Grass] the grass draws per variety this frame: {}", gathered.GetError() );
            // GRASS-SHADOW-BINS-1: the cascades' casters, gathered from the cascade lists the same finalize wrote
            // (and the full list a list-less cascade draws).
            if ( const Common::BoolResultStr gathered = AddDrawGather( graph, kGpuDrawBinCascadesPhase );
                 !gathered )
                LOG_ERROR( "[Grass] the grass casts per variety this frame: {}", gathered.GetError() );
        }

        // The blade levels whose BLAS this frame builds: their vertices, before the view's TLAS block requests the
        // builds (SceneRenderer).
        DESERT_PROFILE_PHASE( grassPhases, "Grass: Blade BLAS pass" );
        if ( const Common::BoolResultStr blades = m_BladeRayTracing.AddPass( graph ); !blades )
            LOG_ERROR( "[Grass] the blade grass is not in the view's TLAS; rays miss it this frame: {}",
                       blades.GetError() );
    }
} // namespace Desert::Graphic::System
