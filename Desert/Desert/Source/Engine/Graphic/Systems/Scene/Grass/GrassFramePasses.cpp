// GrassRenderer's passes of a frame's graph: the variety table, the blade and cull setup, the cull bindings,
// the post-occlusion cull and the draw gather.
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
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRendererDetail.hpp>

namespace Desert::Graphic::System
{
    using namespace GrassDetail;

    Common::BoolResultStr GrassRenderer::WriteVarietyTable( RDG::Builder& graph, const ViewVolumes& volumes,
                                                            const GrassOcclusion& occlusion )
    {
        // CPU-GRASS-POOL-1/8: the candidates and law scales pools were committed once this frame, after every
        // Allocate of it (CommitListPools), before their addresses go into the rows.
        const auto split = []( const uint64_t value ) noexcept
        { return glm::uvec2( static_cast<uint32_t>( value ), static_cast<uint32_t>( value >> 32u ) ); };
        GrassVarietyTableGpu header{};
        std::copy( std::begin( volumes.Camera ), std::end( volumes.Camera ), std::begin( header.CameraPlanes ) );
        std::copy( std::begin( volumes.CascadePlanes ), std::end( volumes.CascadePlanes ),
                   std::begin( header.CascadePlanes ) );
        header.CasterWindOrigin = glm::vec4( glm::vec3( volumes.CascadeWind[0] ), 0.0f );
        header.TrampleWindow    = volumes.TrampleWindow;
        // GRASS-GPU-BASES, THE MESH SECTION LIST (UE 5 InstanceCulling's per-view draw list): every tabled mesh
        // section of the culled varieties, in table row order - what GrassCull's FIRSTS lays the view's mesh
        // range [B, E) out by, into each section's setup records (its Visibility.x, reserved by PrepareVariety
        // after the view's law-row records CommitBladeSetup sized). Per frame in flight, read by address.
        m_MeshSectionList.clear();
        m_VisibilityMeshSectionRecords.clear();
        m_MeshSectionsRef = RDG::BufferRef{};
        const uint64_t setupRecords =
             m_BladeSetupCapacity + uint64_t{ kGrassMeshSectionRecords } * m_BladeSetupSections;
        for ( size_t r = 0; r < m_FrameCull.size() && m_BladeSetupRef.IsValid(); ++r )
        {
            const VarietyGpu& gpu      = *m_FrameCull[r];
            const size_t      sections = std::min( { gpu.MeshVisibilityRows.size(), gpu.MeshVisibilityTabled.size(),
                                                     gpu.MeshVisibility.size() } );
            for ( size_t s = 0; s < sections; ++s )
            {
                if ( gpu.MeshVisibilityTabled[s] == 0u || gpu.MeshVisibility[s] == nullptr )
                    continue;
                const GrassMeshVisibilityGpu& mesh = gpu.MeshVisibilityRows[s];
                if ( uint64_t{ mesh.Visibility.x } + kGrassMeshSectionRecords > setupRecords )
                    return Common::MakeError( std::format( "a mesh section's setup records [{}, +{}) pass the "
                                                           "{}-record setup buffer",
                                                           mesh.Visibility.x, kGrassMeshSectionRecords,
                                                           setupRecords ) );
                GrassMeshSectionRowGpu section{};
                section.Info      = glm::uvec4( static_cast<uint32_t>( r ), mesh.Visibility.x, mesh.Visibility.z, 0u );
                section.LevelRows = mesh.LevelRows;
                m_MeshSectionList.push_back( section );
                m_VisibilityMeshSectionRecords.push_back( mesh.Visibility.x );
            }
        }
        if ( !m_MeshSectionList.empty() )
        {
            const auto listBytes = static_cast<uint32_t>( m_MeshSectionList.size() * sizeof( GrassMeshSectionRowGpu ) );
            if ( !m_MeshSections )
                m_MeshSections = ShaderResources::StorageBuffer::Create( "GrassMeshSections", listBytes, 0 );
            if ( !m_MeshSections )
                return Common::MakeError( std::string( "the mesh section list's buffer was not made" ) );
            if ( const auto wrote = m_MeshSections->SetData( m_MeshSectionList.data(), listBytes ); !wrote.IsSuccess() )
                return wrote;
            const uint64_t listAddress = BufferAddress( m_MeshSections );
            if ( listAddress == 0u )
                return Common::MakeError( std::string( "the mesh section list has no device address" ) );
            if ( const auto imported = Renderer::ImportBuffer( m_MeshSections, m_MeshSectionsImport ); !imported )
                return imported;
            m_MeshSectionsRef   = graph.RegisterExternal( m_MeshSectionsImport, "GrassMeshSections" );
            header.MeshSections = glm::uvec4( split( listAddress ),
                                              static_cast<uint32_t>( m_MeshSectionList.size() ), 0u );
        }
        header.MeshRows             = glm::uvec4( m_VisibilityMeshRows, 0u, 0u );
        std::vector<uint8_t>& image = m_TableImage;
        image.reserve( sizeof( GrassVarietyTableGpu ) + m_FrameCull.size() * sizeof( GrassVarietyRowGpu ) );
        image.resize( sizeof( GrassVarietyTableGpu ) );
        m_FrameCameraHeld = false;
        std::memcpy( image.data(), &header, sizeof( header ) );
        for ( const std::vector<VarietyGpu*>* list : { &m_FrameCull } )
        {
            for ( VarietyGpu* gpu : *list )
            {
                GrassVarietyRowGpu row{};
                // CPU-GRASS-POOL-7: the field is the one buffer of its own; params, chunks, segment table and
                // feedback are the variety's ranges of their pools (CommitVarietyPools).
                if ( gpu->FieldBuffer == nullptr )
                    return Common::MakeError( "a variety's field buffer was not made" );
                if ( const Common::ResultStr<uint64_t> address = gpu->FieldBuffer->GetDeviceAddress(); !address )
                    return Common::MakeFormattedError( "a variety's field buffer has no device address: {}",
                                                       address.GetError() );
                else
                    row.Field = split( address.GetValue() );
                if ( gpu->Params.Bytes == 0u || gpu->Chunks.Bytes == 0u || gpu->TilePool.Bytes == 0u ||
                     gpu->Feedback.Bytes == 0u )
                    return Common::MakeError( "a variety's params, chunks, table or feedback range is empty" );
                row.Params       = split( m_ParamsPool.Address( gpu->Params ) );
                row.Chunks       = split( m_ChunksPool.Address( gpu->Chunks ) );
                row.TilePool     = split( m_SegmentTablesPool.Address( gpu->TilePool ) );
                row.Feedback     = split( m_FeedbackPool.Address( gpu->Feedback ) );
                row.StatsMark    = gpu->StatsMark;
                // CPU-GRASS-POOL-1: the pooled kinds, at the variety's range of their pool; MEM-BUDGET4 D2: the
                // candidates at its rows' share of the view's (ViewCandidatesOf).
                const PoolRange candidates = ViewCandidatesOf( *gpu );
                if ( candidates.Bytes == 0u || gpu->Instances.Bytes == 0u || gpu->Args.Bytes == 0u ||
                     gpu->TraceArgs.Bytes == 0u || gpu->TraceIds.Bytes == 0u )
                    return Common::MakeError( "a variety's pool range was not handed out" );
                // CPU-GRASS-POOL-5: the rows, ids and records at their ranges; the bases make the ids GrassCull
                // writes and the records' firstInstance absolute in the pools (GrassVarietyRowGpu).
                row.Instances      = split( m_InstancesPool.Address( gpu->Instances ) );
                row.Args           = split( m_ArgsPool.Address( gpu->Args ) );
                row.CameraIds      = split( m_IdsPool.Address( gpu->CameraIds ) );
                row.CameraArgs     = split( m_ArgsPool.Address( gpu->CameraArgs ) );
                row.PostArgs       = split( m_ArgsPool.Address( gpu->PostArgs ) );
                row.CascadeArgs    = split( m_ArgsPool.Address( gpu->CascadeArgs ) );
                row.CascadeIds     = split( m_IdsPool.Address( gpu->CascadeIds ) );
                row.FullIds        = split( m_IdsPool.Address( gpu->FullIds ) );
                // GRASS-MEM: the traced list - the full list's records inside the ray-tracing cull radius.
                row.TraceArgs    = split( m_ArgsPool.Address( gpu->TraceArgs ) );
                row.TraceIds     = split( m_IdsPool.Address( gpu->TraceIds ) );
                row.TraceIdsBase = static_cast<uint32_t>( gpu->TraceIds.Offset / kGrassIdBytes );
                row.TraceSphere  = gpu->TraceSphere;
                row.InstancesBase  = static_cast<uint32_t>( gpu->Instances.Offset / sizeof( glm::mat4 ) );
                row.FullIdsBase    = static_cast<uint32_t>( gpu->FullIds.Offset / kGrassIdBytes );
                row.CameraIdsBase  = static_cast<uint32_t>( gpu->CameraIds.Offset / kGrassIdBytes );
                row.CascadeIdsBase = static_cast<uint32_t>( gpu->CascadeIds.Offset / kGrassIdBytes );
                row.Candidates = split( m_CandidatesPool.Address( candidates ) );
                uint32_t flags = 0u;
                if ( gpu->Shape )
                    flags = kRowBlade;
                // FPS-DEVLOST10, ONE CASCADE MASK: the views this frame draws (ViewVolumes::CascadeMask) are the
                // one source; the variety's copy (set by its (re)build, PrepareVariety) is what its sections hand
                // MeshRenderer (list offsets, MeshRendererGpuInstanced sectionCasterOf) and what Info.w hands
                // GrassCull, and the header's planes are laid list k = the k-th set bit of the frame's mask. A row
                // whose copy differs would cull and draw lists against other views' planes and offsets: refused.
                if ( gpu->CascadeMask != volumes.CascadeMask )
                    return Common::MakeFormattedError(
                         "a variety's cascade mask {:#x} is not this frame's {:#x} (its rebuild did not run)",
                         gpu->CascadeMask, volumes.CascadeMask );
                row.Info   = glm::uvec4( gpu->Buckets, gpu->TableWord, flags, gpu->CascadeMask );
                // Never 0 (a chunk the build wrote carries 0), and consecutive generations differ.
                row.LawGeneration = static_cast<uint32_t>( gpu->LawGeneration % 0xFFFFFFFFull ) + 1u;
                row.RowBudget     = gpu->RowBudget;
                row.LodEyes[0]    = gpu->LodEyes[0];
                row.LodEyes[1]    = gpu->LodEyes[1];
                row.Bounds = gpu->CullBounds;
                row.CascadeWords = glm::uvec2( gpu->CascadeArgWords, gpu->CascadeArgWords - gpu->Buckets );
                for ( uint32_t k = 0; k < kGrassCascadeLists; k += 2u )
                    row.CascadeRings[k / 2u] = glm::vec4( gpu->CascadeRings[k], gpu->CascadeRings[k + 1u] );
                // GRASS-CULL-HIER-1, THE CASCADES' LISTS FOLLOW CHANGE (UE: a cached shadow's casters are culled when
                // the cache is redrawn, not every frame): what GrassCull's cascade cull reads - the caster boxes, the
                // wind origin, the row's buffers, counts, bounds and rings, and the instances' generation. A frame
                // a new generation (the law's inputs: the field eye, the tiles) or a new pool culls them anew; so
                // does any other change. Once the lists were culled from the same inputs they hold (kRowCascadesHeld), from the
                // next frame on - GrassCull then copies their drawn counts into that frame's Feedback copy - and the
                // caster boxes are the guard boxes (kCascadeGuardTurn): a still or turning camera culls no cascade.
                if ( list == &m_FrameCull )
                {
                    std::vector<uint32_t>& key = m_CascadeKeyScratch;
                    key.clear();
                    const auto append = [&key]( const auto& value )
                    {
                        static_assert( sizeof( std::remove_cvref_t<decltype( value )> ) % sizeof( uint32_t ) == 0u );
                        const size_t at = key.size();
                        key.resize( at + sizeof( value ) / sizeof( uint32_t ) );
                        std::memcpy( key.data() + at, &value, sizeof( value ) );
                    };
                    append( header.CascadePlanes );
                    append( header.CasterWindOrigin );
                    append( row.Instances );
                    append( row.Args );
                    append( row.CascadeArgs );
                    append( row.CascadeIds );
                    append( row.Chunks );
                    append( row.TilePool );
                    append( row.FullIds );
                    // GRASS-MEM: the traced list is cut from the full list by the frame that culls it, so what
                    // it reads holds it too.
                    append( row.TraceArgs );
                    append( row.TraceIds );
                    append( row.TraceSphere );
                    append( row.Info );
                    append( row.Bounds );
                    append( row.CascadeWords );
                    append( row.CascadeRings );
                    append( gpu->Generation );
                    // GRASS-CULL-COST-3: and the view law's generation - a frame whose law ran out of the rows' slots
                    // culled the lists without those chunks (kGrassLawNoSlot), so the grown rows (a new law
                    // generation) culls them anew instead of holding the short lists.
                    append( row.LawGeneration );
                    if ( key != gpu->CascadeKey )
                    {
                        gpu->CascadeKey.swap( key ); // the old key's storage is the next row's scratch
                        gpu->CascadesCulled = false;
                    }
                    if ( gpu->CascadesCulled )
                        row.Info.z |= kRowCascadesHeld;
                    gpu->CascadesCulled = true;
                    // GPU-GRASS-CULL-1, THE CAMERA'S LISTS FOLLOW CHANGE TOO (UE grass / instanced foliage: a
                    // cluster's cull results stand until the cluster or the view changes): a frame whose cascades
                    // hold (the instances, the law and its rows unchanged) and whose camera planes, HZB
                    // matrix and camera buffers equal the frame that last culled the camera holds that frame's
                    // phase-1 list and candidates - no camera cull runs for the row. Phase 2 still retests the
                    // held candidates against this frame's HZB, so grass an occluder uncovers is drawn; grass one
                    // covers is drawn until the view changes (depth-tested, never lost).
                    CameraCullKey camera{};
                    std::copy( std::begin( volumes.Camera ), std::end( volumes.Camera ),
                               std::begin( camera.Planes ) );
                    const bool testsHzb = occlusion.Hzb.IsValid();
                    if ( testsHzb )
                    {
                        camera.HzbViewProjection = occlusion.PrevViewProjection;
                        camera.Hzb               = glm::uvec4( occlusion.Extent, 1u );
                    }
                    camera.CameraIds     = row.CameraIds;
                    camera.CameraArgs    = row.CameraArgs;
                    camera.PostArgs      = row.PostArgs;
                    camera.Candidates    = row.Candidates;
                    camera.CameraIdsBase = row.CameraIdsBase;
                    camera.InstancesBase = row.InstancesBase;
                    camera.Builds        = gpu->Builds;
                    camera.TrampleWindow = volumes.TrampleWindow;
                    if ( !( camera == gpu->CameraKey ) )
                    {
                        gpu->CameraKey    = camera;
                        gpu->CameraCulled = false;
                    }
                    if ( gpu->CameraCulled && ( row.Info.z & kRowCascadesHeld ) != 0u )
                    {
                        row.Info.z |= kRowCameraHeld;
                        m_FrameCameraHeld = true; // FPS-GRASS-SETUP-FUSE: its slots get mode 7's records
                    }
                    gpu->CameraCulled = true;
                }
                const size_t at = image.size();
                image.resize( at + sizeof( GrassVarietyRowGpu ) );
                std::memcpy( image.data() + at, &row, sizeof( row ) );
            }
        }
        const auto bytes = static_cast<uint32_t>( image.size() );
        if ( !m_Table )
            m_Table = ShaderResources::StorageBuffer::Create( "GrassVarieties", bytes, 0 );
        if ( const auto wrote = m_Table->SetData( image.data(), bytes ); !wrote.IsSuccess() )
            return wrote;
        if ( const auto imported = Renderer::ImportBuffer( m_Table, m_TableImport ); !imported )
            return imported;
        m_TableRef = graph.RegisterExternal( m_TableImport, "GrassVarieties" );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassRenderer::CommitBladeSetup( RDG::Builder& graph )
    {
        m_BladeSetupVarieties.clear();
        m_BladeSetupRef     = RDG::BufferRef{};
        m_BladeSetupAddress = 0u;
        // GRASS-MEM (UE GPU Scene / Nanite: instance data is one record an instance, its buffer made once per
        // view and setting - r.Nanite.MaxVisibleClusters -, never sized by what a frame rasters): a record is its
        // LAW ROW's, record SetupFirst + law row (VarietyGpu::SetupFirst, the variety's first row of the view's
        // rows), so the records are the view's rows - m_ViewRows, the Foliage tier's ViewRowBudget: 64 bytes x
        // 4 194 304 = 256 MB at High - made once per (view, tier), as Instances is. They were one per
        // RASTER-STREAM row (m_VisibilityRows), of which a mesh section owns RowBudget x its rows per instance
        // while only RowBudget records of them were ever written: 2 GB (kGrassVisibilityMaxRows x 64 bytes) for
        // the same 4 194 304 instances (FIELD_Barn, Foliage High, scn-1202-153952).
        // FPS-GRASS-MESH-SETUP-5 (UE GPUScene: a consumer binds the frame's buffer through the graph and indexes
        // it by offset): the buffer follows the view's rows. The mesh resolve no longer reads the records at a
        // device address held in a host-written per-(view x frame) table copy - a growth moved that address
        // under every copy written before it (FIELD_Barn TURN losses scn-1120-175921, scn-1121-082654) - but
        // binds this buffer (GpuInstancedRenderData::SetupRecords, the resolve's GrassMeshSetup block, its read
        // declared on the graph) and reads it at the table's row offset, bounded by the bound buffer's length.
        // GRASS-GPU-BASES: then kGrassMeshSectionRecords records per tabled mesh section (GrassMeshSectionRows,
        // GrassCull's FIRSTS writes them every frame; PrepareVariety reserved them after the view's rows), held
        // in steps of kSectionStep sections and never shrunk while the view's rows stay - a frame's section count
        // never remakes the buffer (and drops the held lists' records) back and forth.
        constexpr uint32_t kSectionStep = 64u;
        const uint64_t     rows = SetupViewRecords( m_ViewRows.Bytes );
        if ( rows != m_BladeSetupCapacity || m_BladeSetup == nullptr ||
             m_MeshSectionsReserved > m_BladeSetupSections )
        {
            const uint32_t sections =
                 std::max( rows == m_BladeSetupCapacity && m_BladeSetup != nullptr ? m_BladeSetupSections : 0u,
                           ( m_MeshSectionsReserved + kSectionStep - 1u ) / kSectionStep * kSectionStep );
            const uint64_t bytes =
                 ( rows + uint64_t{ kGrassMeshSectionRecords } * sections ) * kBladeSetupRecordBytes;
            if ( bytes > std::numeric_limits<uint32_t>::max() )
                return Common::MakeError(
                     std::format( "{} setup records ({} bytes) pass a buffer's 4 GB", rows, bytes ) );
            m_BladeSetup = ShaderResources::StorageBuffer::CreateDeviceLocal( "GrassBladeSetup",
                                                                              static_cast<uint32_t>( bytes ), 5 );
            if ( m_BladeSetup == nullptr )
            {
                m_BladeSetupCapacity = 0u;
                m_BladeSetupSections = 0u;
                return Common::MakeError( std::format( "the {}-byte setup buffer was not made", bytes ) );
            }
            m_BladeSetupCapacity = rows;
            m_BladeSetupSections = sections;
        }
        if ( const Common::BoolResultStr imported = Renderer::ImportBuffer( m_BladeSetup, m_BladeSetupImport );
             !imported )
            return imported;
        m_BladeSetupRef     = graph.RegisterExternal( m_BladeSetupImport, "GrassBladeSetup" );
        m_BladeSetupAddress = BufferAddress( m_BladeSetup );
        if ( m_BladeSetupAddress == 0u )
            return Common::MakeError( std::string( "the setup buffer has no device address" ) );
        return BOOLSUCCESS;
    }

    void GrassRenderer::WriteCullSetup( RDG::Builder& graph, const ViewFrame& frame, const MeshRenderer& meshes )
    {
        // FPS-GRASS-SETUP-FUSE (Ghost of Tsushima, GDC 2021: the compute that appends a visible blade writes its
        // render data in the same thread; was "Grass: Blade Setup Work" + "Grass: Blade Setup", a prefix and a binary
        // search per blade on the graphics queue): per culled row (m_FrameCull's order, the variety table's rows)
        // what GrassCull's appending threads write its camera slots' setup records from - a blade variety's shape, a
        // mesh variety's setup section's rows (FPS-GRASS-MESH-SETUP), the raster's draw-row wind - with the view's
        // camera block and deformation field. Every variety CommitFrame drew with records gets them, on the
        // visibility path this frame or not: they are its own rows, read only by the path that draws it.
        std::vector<GrassBladeSetupRowGpu> rows( std::max<size_t>( m_FrameCull.size(), 1u ) );
        const bool                         records = m_BladeSetupRef.IsValid();
        for ( const BladeSetupVariety& entry : m_BladeSetupVarieties )
        {
            if ( !records )
                break;
            const auto at = std::find( m_FrameCull.begin(), m_FrameCull.end(), entry.Gpu );
            if ( at == m_FrameCull.end() )
                continue;
            GrassBladeSetupRowGpu& row = rows[static_cast<size_t>( at - m_FrameCull.begin() )];
            const VarietyGpu&      gpu = *entry.Gpu;
            row.WindA                  = entry.Wind.A;
            row.WindB                  = entry.Wind.B;
            if ( entry.Mesh )
            {
                // ONE row a variety (FPS-GRASS-BLADE-SETUP): the record is the instance's, the same for every
                // section (MeshSetupSection), at the setup section's rows.
                const auto sections =
                     std::min<size_t>( { entry.Sections, gpu.MeshVisibilityRows.size(),
                                         gpu.MeshVisibilityTabled.size(), gpu.MeshVisibility.size() } );
                const size_t setupSection = MeshSetupSection( gpu.MeshVisibilityTabled );
                if ( setupSection >= sections )
                    continue;
                bool tabled = false;
                for ( size_t s = 0u; s < sections && !tabled; ++s )
                    tabled = gpu.MeshVisibilityTabled[s] != 0u && gpu.MeshVisibility[s] != nullptr;
                const GrassMeshVisibilityGpu& mesh = gpu.MeshVisibilityRows[setupSection];
                if ( !tabled || mesh.Visibility.z == 0u || mesh.Visibility.w == 0u || mesh.Slots.x == 0u )
                    continue;
                // GRASS-GPU-BASES: Visibility = (0, 1: a tabled section, levels, its law rows - RowBudget); the
                // setup's level is the bucket its append took (no CPU bucket firsts). Lists.w: the variety's
                // first setup record, as a blade's (GRASS-MEM: a record lies at w + its law row).
                row.Shape.Visibility = glm::uvec4( 0u, 1u, mesh.Visibility.z, mesh.Slots.x );
                row.Shape.Lists      = glm::uvec4( mesh.Slots.y, 0u, 0u, gpu.SetupFirst );
                row.Kind              = glm::uvec4( kCullSetupMesh, 0u, 0u, 0u );
                continue;
            }
            row.Shape = gpu.ShapeData.Blade;
            row.Kind  = glm::uvec4( kCullSetupBlade, 0u, 0u, 0u );
        }
        m_FrameSetupRows = graph.CreateBuffer( RDG::BufferDesc{ rows.size() * sizeof( GrassBladeSetupRowGpu ) },
                                               "GrassCullSetupRows" );
        graph.QueueBufferUpload( m_FrameSetupRows, std::as_bytes( std::span( rows ) ) );
        // No records this frame (CommitBladeSetup refused, logged): every row kCullSetupNone, the slot bound to a
        // record no thread writes.
        if ( records )
            m_FrameSetupRecords = m_BladeSetupRef;
        else
        {
            static constexpr std::array<std::byte, kBladeSetupRecordBytes> kNoRecord{};
            m_FrameSetupRecords = graph.CreateBuffer( RDG::BufferDesc{ kNoRecord.size() }, "GrassCullNoSetup" );
            graph.QueueStaticBufferUpload( m_FrameSetupRecords, std::span<const std::byte>( kNoRecord ) );
        }
        const ShaderProtocols::Camera cameraBlock = ShaderProtocols::MakeCameraUB( frame );
        m_FrameCamera = graph.CreateBuffer( RDG::BufferDesc{ sizeof( cameraBlock ) }, "GrassCull.CameraUB" );
        graph.QueueBufferUpload( m_FrameCamera,
                                 std::as_bytes( std::span<const ShaderProtocols::Camera>( &cameraBlock, 1 ) ) );
        // The view's deformation field (SceneRenderer adds it before CommitFrame); none: System.Black and zero
        // levels, every read "untouched".
        const DeformationFieldReads& field = meshes.GetFrameDeformationField();
        if ( field.IsValid() )
        {
            m_FrameFieldHeight = field.Height;
            m_FrameFieldDetail = field.Detail;
            m_FrameFieldParams = field.Params;
            return;
        }
        m_FrameFieldHeight = { m_FrameNeutral, m_FrameNeutral };
        m_FrameFieldDetail = { m_FrameNeutral, m_FrameNeutral };
        static constexpr std::array<std::byte, 32u> kNoField{}; // GrassCull DeformationParams: two zero vec4s
        m_FrameFieldParams = graph.CreateBuffer( RDG::BufferDesc{ kNoField.size() }, "GrassCull.NoDeformation" );
        graph.QueueStaticBufferUpload( m_FrameFieldParams, std::span<const std::byte>( kNoField ) );
    }

    void GrassRenderer::BindCull( RDG::PassBuilder& pass, const RDG::TextureRef hzb, const RDG::Access dispatch,
                                  const RDG::Access tiles, const RDG::Access setup )
    {
        pass.Bindings( m_CullLayout.Get( m_Cull->GetSpecification().Shader ),
                       Renderer::GetPipelineRouteFill( *m_Cull ) )
             .Storage( GrassCullShaderParameters::Varieties, m_TableRef, RDG::Access::StorageRead )
             .Storage( GrassCullShaderParameters::CullDispatch, m_FrameDispatch, dispatch )
             .Storage( GrassCullShaderParameters::CullTiles, m_FrameTiles, tiles )
             .Sampler( GrassCullShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
             .Texture( GrassCullShaderParameters::GrassHzbTexture, hzb, RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Uniform( GrassCullShaderParameters::CameraUB, m_FrameCamera )
             .Storage( GrassCullShaderParameters::CullSetupRows, m_FrameSetupRows, RDG::Access::StorageRead )
             .Storage( GrassCullShaderParameters::CullSetupRecords, m_FrameSetupRecords, setup )
             .Texture( GrassCullShaderParameters::DeformHeight0, m_FrameFieldHeight[0], RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Texture( GrassCullShaderParameters::DeformHeight1, m_FrameFieldHeight[1], RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Texture( GrassCullShaderParameters::DeformDetail0, m_FrameFieldDetail[0], RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Texture( GrassCullShaderParameters::DeformDetail1, m_FrameFieldDetail[1], RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Storage( GrassCullShaderParameters::DeformationParams, m_FrameFieldParams, RDG::Access::StorageRead )
             .Sampler( GrassCullShaderParameters::DeformationFieldSampler, RDG::SamplerDesc::PointClamp() )
             .PushConstants<ShaderPush::GrassCull>();
    }

    bool GrassRenderer::AddFramePostOcclusion( RDG::Builder& graph, const RDG::TextureRef hzb,
                                               const glm::mat4& viewProjection, const glm::uvec3& extent )
    {
        // A tested frame culls every variety's camera list (AddFrame), so m_FrameCull is the frame's whole list,
        // the variety table's first rows; the table and the dispatch buffer are this graph's (AddFrame).
        if ( !m_FrameTested || m_FrameCull.empty() || !m_FrameTable || !m_Cull )
            return false;
        // No HZB of this frame (GrassCull.shader Hzb.z = 0): nothing to re-test against, so every candidate is
        // appended - drawn once more than an HZB would let through, never dropped.
        const bool            tests = hzb.IsValid();
        const RDG::TextureRef bound = tests ? hzb : m_FrameNeutral;
        ShaderPush::GrassCull         post;
        post.HzbViewProjection = viewProjection;
        post.Hzb  = tests ? glm::uvec4( extent, kCullModePostOcclusion ) : glm::uvec4( 0u, 0u, 0u, kCullModePostOcclusion );
        post.Rows = glm::uvec4( static_cast<uint32_t>( m_FrameCull.size() ), 0u, 0u, 0u );
        ShaderPush::GrassCull finalize = post;
        finalize.Hzb.w         = kCullModePostFinalize;
        graph.AddPass(
             tests ? "Grass: Post-Occlusion" : "Grass: Post-Occlusion (no HZB)", RDG::PassFlags::Compute,
             [this, bound]( RDG::PassBuilder& pass )
             {
                 BindCull( pass, bound, RDG::Access::StorageRead, RDG::Access::StorageRead, RDG::Access::StorageWrite );
                 pass.Read( m_FrameDispatch, RDG::Access::IndirectArgs );
                 pass.Read( m_InstancesPool.Ref(), RDG::Access::StorageRead ); // the candidates' law rows (setup)
                 pass.Read( m_CandidatesPool.Ref(),
                            RDG::Access::StorageRead ); // the view's candidates (m_ViewCandidates)
                 // Every list's ids and records are ranges of one pool each (CPU-GRASS-POOL-5): the full
                 // list's counts are read and the camera list's written in the same buffer, one access.
                 if ( !m_FrameCull.empty() )
                 {
                     pass.Write( m_IdsPool.Ref(), RDG::Access::StorageWrite );
                     pass.Write( m_ArgsPool.Ref(), RDG::Access::StorageWrite );
                 }
             },
             [this, post, dispatchBuffer = m_FrameDispatch]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 // One thread per candidate of every row: the groups the camera cull's finalize (Camera Cull's
                 // last group) laid out.
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( post );
                 return Renderer::DispatchComputeIndirect( bindings, *m_Cull, dispatchBuffer, kPostDispatchOffset );
             } );

        graph.AddPass(
             "Grass: Post-Occlusion Finalize", RDG::PassFlags::Compute,
             [this, bound]( RDG::PassBuilder& pass )
             {
                 BindCull( pass, bound, RDG::Access::StorageRead, RDG::Access::StorageRead, RDG::Access::StorageRead );
                 if ( !m_FrameCull.empty() )
                 {
                     pass.Write( m_ArgsPool.Ref(), RDG::Access::StorageWrite ); // camera -> post records
                     pass.Write( m_FeedbackPool.Ref(), RDG::Access::StorageWrite );
                 }
             },
             [this, finalize]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return DispatchOneGroup( context, *m_Cull, finalize ); } );
        if ( const Common::BoolResultStr gathered = AddDrawGather( graph, 1u ); !gathered )
            LOG_ERROR( "[Grass] the post-occlusion grass draws per variety this frame: {}", gathered.GetError() );
        return true;
    }

    Common::BoolResultStr GrassRenderer::AddDrawGather( RDG::Builder& graph, const uint32_t phase )
    {
        GpuDrawBinFrame& table   = m_DrawBins[phase];
        DrawBinBuffers&  buffers = m_DrawBinBuffers[phase];
        table.Open               = false;
        if ( phase == 0u )
            m_DrawBins[1].Open = false; // a frame without the post-occlusion gather draws its phase per variety
        if ( m_DrawCompact == nullptr || m_FrameCull.empty() )
            return BOOLSUCCESS;
        // THE TABLE FROM WHAT THE PHASE ADMITS (UE InstanceCulling): each section's slots of one list
        // (MeshRenderer::DrawBinSlots: a mesh's drawn submeshes x its levels, a blade's strip levels; summed per
        // variety where its sections are built) x the lists of the phase - what DrawBinsOf reserves by.
        uint64_t slots = 0u;
        for ( const VarietyGpu* gpu : m_FrameCull )
        {
            if ( phase == kGpuDrawBinCascadesPhase )
                slots += uint64_t{ gpu->BinCastSlots } * MeshRenderer::kDrawBinCascadeLists;
            else
                slots += uint64_t{ gpu->BinSlots } * MeshRenderer::kDrawBinCameraLists;
        }
        const uint64_t bounded = std::clamp<uint64_t>( slots, kDrawBinMinSlots, kDrawBinMaxEntries );
        uint32_t       need    = static_cast<uint32_t>( bounded );
        if ( table.Overflow )
            need = std::min( std::max( need, table.SlotCapacity * 2u ), kDrawBinMaxEntries );
        table.Overflow = false;
        if ( need > table.SlotCapacity || buffers.Commands == nullptr )
        {
            using Buffer     = ShaderResources::StorageBuffer;
            const auto bytes = [need]( const uint64_t each ) { return static_cast<uint32_t>( need * each ); };
            const uint32_t commandBytes = bytes( kGpuDrawBinCommandBytes );
            buffers.Commands = Buffer::CreateDeviceLocal( "GrassDrawBinCmds", commandBytes, 1 );
            buffers.Slots    = Buffer::CreateDeviceLocal( "GrassDrawBinSlots", bytes( kGpuDrawBinRowBytes ), 2 );
            buffers.Counts   = Buffer::CreateDeviceLocal( "GrassDrawBinCount", bytes( kGpuDrawBinCountBytes ), 3 );
            buffers.Entries  = Buffer::Create( "GrassDrawBinEntries", bytes( sizeof( GpuDrawCompactEntry ) ), 0 );
            buffers.Rows     = Buffer::Create( "GrassDrawBinRows", bytes( sizeof( GpuInstanceDrawRow ) ), 0 );
            if ( !buffers.Commands || !buffers.Slots || !buffers.Counts || !buffers.Entries || !buffers.Rows )
            {
                buffers            = DrawBinBuffers{};
                table.SlotCapacity = 0u;
                return Common::MakeError( std::string( "GrassRenderer: the bins' buffers were not made" ) );
            }
            table.SlotCapacity  = need;
            table.EntryCapacity = std::min( need, kDrawBinMaxEntries );
            table.BinCapacity   = need;
        }
        for ( const auto& [buffer, into] : { std::pair{ &buffers.Commands, &buffers.CommandsImport },
                                             std::pair{ &buffers.Slots, &buffers.SlotsImport },
                                             std::pair{ &buffers.Counts, &buffers.CountsImport },
                                             std::pair{ &buffers.Entries, &buffers.EntriesImport } } )
            if ( const Common::BoolResultStr imported = Renderer::ImportBuffer( *buffer, *into ); !imported )
                return imported;
        table.Refs.Commands = graph.RegisterExternal( buffers.CommandsImport, "GrassDrawBinCommands" );
        table.Refs.DrawRows = graph.RegisterExternal( buffers.SlotsImport, "GrassDrawBinSlots" );
        table.Refs.Counts   = graph.RegisterExternal( buffers.CountsImport, "GrassDrawBinCounts" );
        buffers.EntriesRef  = graph.RegisterExternal( buffers.EntriesImport, "GrassDrawBinEntries" );
        table.SlotsAddress  = BufferAddress( buffers.Slots );
        table.RowsAddress   = BufferAddress( buffers.Rows ); // this frame's copy, which the clear's run uploads
        if ( table.SlotsAddress == 0u || table.RowsAddress == 0u )
            return Common::MakeError( std::string( "GrassRenderer: the bins' buffers have no address" ) );
        table.Entries.clear();
        table.Rows.clear();
        table.Slots = 0u;
        table.Bins  = 0u;
        table.BinReads.Clear(); // the chunks keep their capacity (FPS-CPU2-GRASS)
        table.Verdicts.clear();
        table.VerdictOf.Clear();
        table.Reserved = 0u;
        table.Open = true;

        // The two runs (Compact.w): the clear of every bin's count, then the gather, its own pass so the graph
        // puts the barrier between the writes of the counts. The clear's run also uploads the entries and the
        // rows: by then every draw setup of the frame has filled the table (RDG::Builder::AddPass runs a setup at once).
        const auto declare = [this, phase]( RDG::PassBuilder& pass )
        {
            const GpuDrawBinFrame& bins = m_DrawBins[phase];
            const RDG::Access      out  = RDG::Access::StorageWrite;
            pass.Bindings( m_DrawCompactLayout.Get( m_DrawCompact->GetSpecification().Shader ),
                           Renderer::GetPipelineRouteFill( *m_DrawCompact ) )
                 .Storage( GrassDrawCompactShaderParameters::CompactTable, m_DrawBinBuffers[phase].EntriesRef,
                           RDG::Access::StorageRead )
                 .Storage( GrassDrawCompactShaderParameters::CompactCommands, bins.Refs.Commands, out )
                 .Storage( GrassDrawCompactShaderParameters::CompactDrawRows, bins.Refs.DrawRows, out )
                 .Storage( GrassDrawCompactShaderParameters::CompactCounts, bins.Refs.Counts, out )
                 .PushConstants<ShaderPush::GrassDrawCompact>();
            // The records the entries copy, by address: every list of the phase the varieties' culls wrote.
            for ( const VarietyGpu* gpu : m_FrameCull )
            {
                if ( phase == kGpuDrawBinCameraPhase )
                {
                    pass.Read( gpu->CameraRefs.Args, RDG::Access::StorageRead );
                    pass.Read( gpu->Refs.Args, RDG::Access::StorageRead );
                }
                else if ( phase == kGpuDrawBinCascadesPhase )
                {
                    // A cascade's own list (its records and their rest twins) or the full list it draws without
                    // one.
                    pass.Read( gpu->CascadeRefs.Args, RDG::Access::StorageRead );
                    pass.Read( gpu->Refs.Args, RDG::Access::StorageRead );
                }
                else
                    pass.Read( gpu->PostRefs.Args, RDG::Access::StorageRead );
            }
        };
        // The camera's and cascades' gathers close the camera cull's async segment (CullPassFlags); the
        // post-occlusion one follows its graphics-queue cull.
        RDG::PassFlags flags = RDG::PassFlags::Compute;
        if ( phase != kGpuDrawBinPostPhase )
            flags = CullPassFlags();
        std::string clearName  = "Grass: Draw Gather Clear";
        std::string gatherName = "Grass: Draw Gather";
        if ( phase == kGpuDrawBinPostPhase )
        {
            clearName += " Post-Occlusion";
            gatherName += " Post-Occlusion";
        }
        else if ( phase == kGpuDrawBinCascadesPhase )
        {
            clearName += " Cascades";
            gatherName += " Cascades";
        }
        graph.AddPass( clearName, flags, declare,
                       [this, phase]( RDG::PassContext& context ) -> Common::BoolResultStr
                       {
                           GpuDrawBinFrame& bins    = m_DrawBins[phase];
                           DrawBinBuffers&  storage = m_DrawBinBuffers[phase];
                           bins.Open                = false; // every draw setup of the frame is done
                           if ( bins.Entries.empty() )
                               return BOOLSUCCESS;
                           const size_t entryBytes = bins.Entries.size() * sizeof( GpuDrawCompactEntry );
                           const size_t rowBytes   = bins.Rows.size() * sizeof( GpuInstanceDrawRow );
                           if ( const auto wrote = storage.Entries->SetData( bins.Entries.data(), entryBytes );
                                !wrote.IsSuccess() )
                               return wrote;
                           if ( const auto wrote = storage.Rows->SetData( bins.Rows.data(), rowBytes );
                                !wrote.IsSuccess() )
                               return wrote;
                           const ShaderPush::GrassDrawCompact clear{
                                glm::uvec4( 0u, 0u, bins.Bins, 0u ),
                                glm::uvec4( bins.SlotCapacity, bins.BinCapacity, 0u, 0u ) };
                           RDG::PassBindings          bindings( context, context.GetBindingBlock( 0 ) );
                           bindings.PushConstants( clear );
                           const uint32_t groups = ( bins.Bins + 63u ) / 64u;
                           return Renderer::DispatchCompute( bindings, *m_DrawCompact, groups, 1, 1 );
                       } );
        graph.AddPass( gatherName, flags, declare,
                       [this, phase]( RDG::PassContext& context ) -> Common::BoolResultStr
                       {
                           const GpuDrawBinFrame& bins = m_DrawBins[phase];
                           if ( bins.Entries.empty() )
                               return BOOLSUCCESS;
                           uint32_t longest = 0u;
                           for ( const GpuDrawCompactEntry& entry : bins.Entries )
                               longest = std::max( longest, entry.Count );
                           const uint32_t             entries = static_cast<uint32_t>( bins.Entries.size() );
                           const ShaderPush::GrassDrawCompact gather{
                                glm::uvec4( entries, longest, bins.Bins, 1u ),
                                glm::uvec4( bins.SlotCapacity, bins.BinCapacity, 0u, 0u ) };
                           RDG::PassBindings          bindings( context, context.GetBindingBlock( 0 ) );
                           bindings.PushConstants( gather );
                           const uint32_t groups = ( longest + 63u ) / 64u;
                           return Renderer::DispatchCompute( bindings, *m_DrawCompact, groups, entries, 1 );
                       } );
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic::System
