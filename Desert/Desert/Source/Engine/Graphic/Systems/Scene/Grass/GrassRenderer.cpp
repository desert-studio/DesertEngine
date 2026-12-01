// Ported from UE 5.8 Engine/Source/Runtime/Landscape/Private/LandscapeGrass.cpp:2032-2080 (FGrassBuilderBase: the
// grid size from GrassDensity) and :2378-2520 (FAsyncGrassBuilder::Build, its grid branch), adapted: the instances
// are built on the GPU once per world tile of a world-aligned grid around the view and kept while the tile is
// within the cull radius (GRASS-TILE-1, Programs/Grass/GrassGenerate.shader; UE builds them on worker threads per
// landscape component into HISM tiles), culled per view into the drawn lists, and drawn by indirect draws through
// the mesh renderer's instanced cells (GpuInstances.hpp) instead of a HISM component.
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRendererDetail.hpp>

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
        if ( quality.LodScreenPixels > 0.0f )
            lens.FarLodScale = lens.PixelsPerUnit / quality.LodScreenPixels;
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
    };

    GrassRenderer::GrassRenderer( SceneRenderer* sceneRenderer, const std::shared_ptr<Framebuffer>& targetFramebuffer )
         : RenderSystem( sceneRenderer, targetFramebuffer )
    {
    }

    GrassRenderer::~GrassRenderer() = default;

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
        NoteVarietyTextureDemand( variety, *mesh, *field.Field, frame,
                                  ScaledPlacement( variety.Placement, m_Quality ).EndCullDistance,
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
        m_FrameTilePoolCap.reset();
        m_TileTableImage.clear();
        m_Settling       = false;
        m_FrameTested    = testsHzb;
        m_FrameNeutral   = occlusion.Neutral;
        m_FrameTable     = false;
        m_VisibilityRows = 0;
        m_VisibilitySectionFirstRows.clear();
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
    }

    void GrassRenderer::PlanFrame() noexcept
    {
        // FPS-GRASS-PLAN, on the caller's setup task (SceneRenderer "Grass: Plan frame"). It writes the grass's
        // own state only - the planned entries, the list pools' CPU ranges, the visibility rows, the feedback
        // marks, m_Settling - and reads the view, the queue, the field words and the mesh renderer's fitted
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
                       .Capacity         = gpu->Capacity,
                       .BucketCapacities = gpu->BucketCapacities,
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

            graph.AddPass(
                 "Grass: Camera Cull", cullFlags,
                 [this, hzb]( RDG::PassBuilder& pass )
                 {
                     // The chunk pass over the tile pass's tiles: the law, the chunks' views and (FPS-GRASS-CULL-2)
                     // the met chunks' records into the lists. Its last group to finish runs the camera cull's
                     // finalize (FPS-GRASS-CULL-COST, GrassCull CameraCullGroup) - the camera's and the full list's
                     // records, the cascades' lists, Feedback and phase 2's dispatch (CullDispatch [1] and the rows'
                     // y, its done count before) - so no pass follows it on the async chain.
                     BindCull( pass, hzb, RDG::Access::StorageWrite, RDG::Access::StorageRead, RDG::Access::StorageWrite );
                     pass.Read( m_FrameTiles, RDG::Access::IndirectArgs );
                     // FPS-ARCH-GRASSROWS: every variety's law rows (LawChunk writes them, the instance cull reads
                     // them by id), one pool.
                     pass.Write( m_InstancesPool.Ref(), RDG::Access::StorageWrite );
                     pass.Write( m_CandidatesPool.Ref(), RDG::Access::StorageWrite );
                     // The view law's records: every held segment, declared once (CPU-GRASS-POOL-2).
                     DeclareTileSegments( pass, RDG::Access::StorageRead );
                     for ( const VarietyGpu* gpu : m_FrameCull )
                     {
                         pass.Write( m_ChunksPool.Ref(), RDG::Access::StorageWrite ); // the law words (LawChunk)
                         pass.Read( m_SegmentTablesPool.Ref(), RDG::Access::StorageRead );
                         pass.Read( m_ParamsPool.Ref(), RDG::Access::StorageRead );
                         pass.Read( gpu->FieldRef, RDG::Access::StorageRead );
                         pass.Write( gpu->Refs.Ids, RDG::Access::StorageWrite ); // the full list
                         pass.Write( gpu->Refs.Args, RDG::Access::StorageWrite ); // the law's bucket table, its counts
                         pass.Write( gpu->CameraRefs.Ids, RDG::Access::StorageWrite );
                         pass.Write( gpu->CameraRefs.Args, RDG::Access::StorageWrite );
                         pass.Write( gpu->CascadeRefs.Ids, RDG::Access::StorageWrite );
                         pass.Write( gpu->CascadeRefs.Args, RDG::Access::StorageWrite );
                         pass.Write( m_FeedbackPool.Ref(), RDG::Access::StorageWrite ); // the finalize's counts
                     }
                 },
                 [this, cull, tilesBuffer = m_FrameTiles]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     // GrassCull kChunkGroupsPerTile groups per tile: the dispatch the tile pass grew
                     // (TileCommand, one group at least).
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( cull );
                     return Renderer::DispatchComputeIndirect( bindings, *m_Cull, tilesBuffer, 0u );
                 } );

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
