// GrassRenderer's shared buffer pools (CPU-GRASS-POOL-1..7): BufferPool's ranges and the per-frame commit of the
// list and variety pools.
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

    namespace
    {
        // CPU-GRASS-POOL-1: a range starts on this many bytes (any record a pooled kind holds is at most a uvec4,
        // and the variety table's addresses are read as 16-byte aligned), and a pool is at most a storage buffer's
        // 4 GB (StorageBuffer::CreateDeviceLocal's size), kept aligned.
        constexpr uint64_t kPoolAlignment = 256u;
        constexpr uint64_t kPoolMaxBytes  = uint64_t{ UINT32_MAX } & ~( kPoolAlignment - 1u );
    } // namespace

    bool GrassRenderer::BufferPool::Allocate( PoolRange& range, const uint64_t bytes )
    {
        const uint64_t size =
             ( std::max( bytes, uint64_t{ 1u } ) + m_Alignment - 1u ) & ~( m_Alignment - 1u );
        // MEM-BUDGET2 D12: a range of the size asked is kept - parking it and appending its successor held both
        // for MaxFramesInFlight frames, which a remake sized the pool by.
        if ( range.Bytes == size )
            return true;
        Release( range );
        ReclaimRetired();
        const auto hold = [this, &range]( const PoolRange taken )
        {
            range = taken;
            m_Held.push_back( HeldRange{ &range, taken } );
            m_LiveBytes += taken.Bytes;
        };
        for ( auto run = m_Free.begin(); run != m_Free.end(); ++run )
        {
            if ( run->Bytes < size )
                continue;
            const PoolRange taken{ run->Offset, size };
            run->Offset += size;
            run->Bytes -= size;
            if ( run->Bytes == 0u )
                m_Free.erase( run );
            hold( taken );
            return true;
        }
        if ( size > kPoolMaxBytes - m_End )
            return false;
        hold( PoolRange{ m_End, size } );
        m_End += size;
        return true;
    }

    void GrassRenderer::BufferPool::Release( PoolRange& range )
    {
        if ( range.Bytes == 0u )
            return;
        const auto held = std::find_if( m_Held.begin(), m_Held.end(),
                                        [&range]( const HeldRange& h ) noexcept { return h.Holder == &range; } );
        if ( held == m_Held.end() || held->Range.Offset != range.Offset || held->Range.Bytes != range.Bytes )
        {
            // Not the range this pool handed to this holder (a copy of one): parking it would free bytes their
            // holder still reads.
            LOG_ERROR(
                 "[Grass] the {} pool was given back a range ({} bytes at {}) it did not hand to that holder; "
                 "it stays held",
                 m_Name, range.Bytes, range.Offset );
            range = PoolRange{};
            return;
        }
        m_LiveBytes -= held->Range.Bytes;
        *held = m_Held.back();
        m_Held.pop_back();
        m_Retired.Park( range, ::Desert::Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
        range = PoolRange{};
    }

    void GrassRenderer::BufferPool::Repack()
    {
        if ( !m_RepackDue || m_PackOwed || m_Memory == PoolMemory::Readback || !m_Buffer )
            return;
        m_RepackDue = false;
        // Every live range in offset order from 0: its holder's Offset moves now (the frame start, before any
        // Allocate or Offset read), the next Commit's copies carry its bytes (adjacent moves merged into one
        // copy). The parked ranges and the free runs were the old buffer's, which that Commit retires whole once
        // no frame in flight names it.
        std::sort( m_Held.begin(), m_Held.end(), []( const HeldRange& a, const HeldRange& b ) noexcept
                   { return a.Range.Offset < b.Range.Offset; } );
        m_Moves.clear();
        uint64_t end = 0u;
        for ( HeldRange& held : m_Held )
        {
            const PoolRange from = held.Range;
            if ( !m_Moves.empty() && m_Moves.back().From + m_Moves.back().Bytes == from.Offset &&
                 m_Moves.back().To + m_Moves.back().Bytes == end )
                m_Moves.back().Bytes += from.Bytes;
            else
                m_Moves.push_back( RangeMove{ from.Offset, end, from.Bytes } );
            held.Range.Offset   = end;
            held.Holder->Offset = end;
            end += from.Bytes;
        }
        m_Free.clear();
        m_Retired.Clear();
        m_End      = end;
        m_PackOwed = true;
    }

    void GrassRenderer::BufferPool::ReclaimRetired()
    {
        const ::Desert::Engine::FrameManager& frames = ::Desert::Engine::FrameManager::GetInstance();
        m_Due.clear();
        m_Retired.TakeDue( frames.GetAbsoluteFrameCount(), frames.GetMaxFramesInFlight(), m_Due );
        for ( const PoolRange& range : m_Due )
            FreeNow( range );
    }

    void GrassRenderer::BufferPool::FreeNow( const PoolRange& range )
    {
        auto run = std::lower_bound( m_Free.begin(), m_Free.end(), range.Offset,
                                     []( const PoolRange& free, const uint64_t offset ) noexcept
                                     { return free.Offset < offset; } );
        run      = m_Free.insert( run, range );
        if ( const auto next = std::next( run ); next != m_Free.end() && run->Offset + run->Bytes == next->Offset )
        {
            run->Bytes += next->Bytes;
            m_Free.erase( next );
        }
        if ( run != m_Free.begin() )
        {
            const auto previous = std::prev( run );
            if ( previous->Offset + previous->Bytes == run->Offset )
            {
                previous->Bytes += run->Bytes;
                run = std::prev( m_Free.erase( run ) );
            }
        }
        if ( run->Offset + run->Bytes == m_End )
        {
            m_End = run->Offset;
            m_Free.erase( run );
        }
    }

    Common::BoolResultStr GrassRenderer::BufferPool::Commit( RDG::Builder& graph )
    {
        // CPU-GRASS-POOL-8: the buffer a growth replaces, which this frame's graph copies from; parked with this
        // frame on every way out (FrameManager::RetireAfterFrames: it dies once no frame in flight names it).
        std::shared_ptr<ShaderResources::StorageBuffer> previous;
        struct RetireOnExit
        {
            std::shared_ptr<ShaderResources::StorageBuffer>* Buffer;
            ~RetireOnExit()
            {
                ::Desert::Engine::FrameManager::GetInstance().RetireAfterFrames( std::move( *Buffer ) );
            }
        } retire{ &previous };
        const uint64_t need    = std::max( m_End, kPoolAlignment );
        uint64_t       carried = 0u; // the predecessor's bytes this frame's graph copies into the new buffer
        const bool     packed  = m_PackOwed;
        m_PackOwed             = false;
        m_Repacked             = false;
        if ( !m_Buffer || m_Room < need || packed )
        {
            // MEM-BUDGET2 D12: exactly what the ranges span (no reserve: a growth remakes the pool, and a pool its
            // ranges left packs back, Repack). UE's GPU Scene (AddCopyBufferPass on resize): the old buffer's
            // bytes are copied into the new one, so every range keeps its contents - a grown pool's at their
            // offsets, a packed pool's at their new ones (m_Moves); only the address moves.
            const uint64_t room = std::min( need, kPoolMaxBytes );
            // CPU-GRASS-POOL-7: a readback pool's copies are the frames in flight's GPU writes, which a copy
            // of this frame's cannot carry: a remade one starts empty (Epoch).
            const bool readback = m_Memory == PoolMemory::Readback;
            previous            = std::move( m_Buffer );
            if ( !packed )
                m_Moves.clear();
            // A pack (a device-local pool with a buffer, Repack) carries only the ranges it moved; a growth the
            // whole predecessor.
            if ( packed )
                for ( const RangeMove& move : m_Moves )
                    carried += move.Bytes;
            else if ( !readback && previous )
                carried = m_Room;
            m_Repacked = packed;
            m_Address  = 0u;
            m_Room     = 0u;
            const auto size = static_cast<uint32_t>( room );
            if ( readback )
                m_Buffer = ShaderResources::StorageBuffer::CreateReadback( m_Name, size, m_Binding );
            else
                m_Buffer = ShaderResources::StorageBuffer::CreateDeviceLocal( m_Name, size, m_Binding );
            // Nothing to carry into on a refusal: what the ranges held is lost; the next Commit makes a pool.
            if ( !m_Buffer )
            {
                ++m_Epoch;
                return Common::MakeFormattedError( "the {} pool ({} bytes) was not made", m_Name, room );
            }
            const Common::ResultStr<uint64_t> address = m_Buffer->GetDeviceAddress();
            if ( !address )
            {
                m_Buffer.reset(); // never imported: no graph names it
                ++m_Epoch;
                return Common::MakeFormattedError( "the {} pool has no device address: {}", m_Name,
                                                   address.GetError() );
            }
            m_Address = address.GetValue();
            m_Room    = room;
            // REGR-CPU13: a growth moves the pool's address; every cache keyed on the Epoch (rows, args, the
            // cull's keys) is a new generation, so nothing keeps the retired buffer's address.
            ++m_Epoch;
            if ( packed )
            {
                LOG_INFO( "[Grass] the {} pool was packed to its live {} bytes (epoch {})", m_Name, room,
                          m_Epoch );
            }
            else if ( carried != 0u )
            {
                LOG_WARN( "[Grass] the {} pool grew to {} bytes (epoch {})", m_Name, room, m_Epoch );
            }
        }
        if ( const Common::BoolResultStr imported = Renderer::ImportBuffer( m_Buffer, m_Import ); !imported )
        {
            if ( carried != 0u )
                ++m_Epoch; // the copy never runs: the new buffer's ranges start empty
            return imported;
        }
        if ( m_Memory == PoolMemory::Readback )
        {
            // The frame in flight's copy (the one ImportBuffer imported): taken every frame, never kept.
            const Common::ResultStr<uint64_t> address = m_Buffer->GetDeviceAddress();
            if ( !address )
                return Common::MakeFormattedError( "the {} pool's frame copy has no device address: {}", m_Name,
                                                   address.GetError() );
            m_Address = address.GetValue();
        }
        m_Ref = graph.RegisterExternal( m_Import, m_Name );
        if ( carried != 0u )
        {
            if ( const Common::BoolResultStr imported = Renderer::ImportBuffer( previous, m_PreviousImport );
                 !imported )
            {
                ++m_Epoch; // the copy cannot run: the ranges start empty in the new buffer
                return imported;
            }
            const RDG::BufferRef source = graph.RegisterExternal( m_PreviousImport, m_Name );
            if ( !packed )
                graph.AddCopyBufferPass( source, 0u, m_Ref, 0u, carried );
            for ( const RangeMove& move : m_Moves )
                graph.AddCopyBufferPass( source, move.From, m_Ref, move.To, move.Bytes );
        }
        m_Moves.clear();
        // MEM-BUDGET2 D12: live bytes under 3/4 of the room for MaxFramesInFlight Commits in a row (by then the
        // ranges a smaller Foliage tier or a rebuilt variety left are given back) pack the pool at the next
        // frame's start (Repack).
        if ( m_Memory == PoolMemory::DeviceLocal && m_Room != 0u && m_LiveBytes * 4u < m_Room * 3u )
        {
            if ( ++m_SlackFrames >= ::Desert::Engine::FrameManager::GetInstance().GetMaxFramesInFlight() )
            {
                m_RepackDue   = true;
                m_SlackFrames = 0u;
            }
        }
        else
            m_SlackFrames = 0u;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassRenderer::CommitListPools( RDG::Builder& graph )
    {
        if ( m_Frame.empty() )
            return BOOLSUCCESS; // nothing reads the pools this frame
        // GRASS-STABLE (UE Nanite: the visible-cluster buffers are made once per view and its settings): the rows
        // and the camera candidates are one range each handed out once per (view, Foliage tier) - the
        // candidates on the view's first HZB-tested frame of it - (AssignRowBudgets, m_ViewRows,
        // m_ViewCandidates), so the instances and candidates pools are (re)made only on the frame that handed
        // them out or on a pack (MEM-BUDGET2 D12, the ranges' bytes carried); any other frame's remake is a
        // defect, said as one.
        const uint64_t instancesBefore  = m_InstancesPool.Epoch();
        const uint64_t candidatesBefore = m_CandidatesPool.Epoch();
        for ( BufferPool* pool :
              { &m_InstancesPool, &m_IdsPool, &m_ArgsPool, &m_CandidatesPool } )
            if ( const Common::BoolResultStr committed = pool->Commit( graph ); !committed )
                return committed;
        if ( m_InstancesPool.Epoch() != instancesBefore && !m_ViewRowsHanded && !m_InstancesPool.Repacked() )
            LOG_ERROR( "[Grass] the instances pool was remade (epoch {}) on a frame that handed out no view rows "
                       "(the Foliage tier as before): the rows are fixed per view and tier",
                       m_InstancesPool.Epoch() );
        if ( m_CandidatesPool.Epoch() != candidatesBefore && !m_ViewCandidatesHanded &&
             !m_CandidatesPool.Repacked() )
            LOG_ERROR( "[Grass] the candidates pool was remade (epoch {}) on a frame that handed out no view "
                       "candidates (the Foliage tier and the HZB as before): the candidates are fixed per view "
                       "and tier",
                       m_CandidatesPool.Epoch() );
        // GPU-COST-22: every list reads the one Instances through its ids (GpuInstanceRefs::Ids); the ids are
        // absolute, so only Args' offset is the list's own.
        const auto refsOf = [this]( GpuInstanceRefs& refs, const PoolRange& args ) noexcept
        {
            refs.Instances   = m_InstancesPool.Ref();
            refs.Ids         = m_IdsPool.Ref();
            refs.Args        = m_ArgsPool.Ref();
            refs.ArgsOffset  = args.Offset;
            refs.ArgsAddress = m_ArgsPool.Address( args ); // a compacted bin's gather reads them
        };
        // After the commit: its grow copy (a Copy pass of this graph) carries every range first, then each
        // upload writes its own range, ordered after that copy by the graph.
        const uint64_t instancesEpoch = m_InstancesPool.Epoch();
        const uint64_t epoch          = m_ArgsPool.Epoch();
        for ( VarietyGpu* const gpu : m_Frame )
        {
            // A remade pool's ranges hold nothing: the lists are culled anew (and lawed anew: Args holds a mesh
            // level's half screen size the law reads).
            if ( gpu->InstancesPoolEpoch != instancesEpoch || gpu->ArgsPoolEpoch != epoch )
                ++gpu->Generation;
            // ...and the law's rows (FPS-ARCH-GRASSROWS: Instances holds them) are lawed anew.
            if ( gpu->InstancesPoolEpoch != instancesEpoch || gpu->ArgsPoolEpoch != epoch )
                ++gpu->LawGeneration;
            gpu->InstancesPoolEpoch = instancesEpoch;
            gpu->ArgsPoolEpoch      = epoch;
            refsOf( gpu->Refs, gpu->Args );
            refsOf( gpu->CameraRefs, gpu->CameraArgs );
            refsOf( gpu->PostRefs, gpu->PostArgs );
            refsOf( gpu->CascadeRefs, gpu->CascadeArgs ); // the cascades' bins gather them
            refsOf( gpu->TraceRefs, gpu->TraceArgs );     // the TLAS's rows read them
            if ( gpu->ArgsEpoch == epoch || gpu->Args.Bytes == 0u )
                continue;
            for ( const auto& [range, words] : { std::pair{ &gpu->Args, &gpu->ArgsWords },
                                                 std::pair{ &gpu->CameraArgs, &gpu->CameraArgsWords },
                                                 std::pair{ &gpu->PostArgs, &gpu->PostArgsWords },
                                                 std::pair{ &gpu->TraceArgs, &gpu->TraceArgsWords },
                                                 std::pair{ &gpu->CascadeArgs, &gpu->CascadeArgsWords } } )
                if ( range->Bytes != 0u && !words->empty() )
                {
                    const std::span<const uint32_t> view( words->data(), words->size() );
                    graph.QueueBufferUpload( m_ArgsPool.Ref(), range->Offset, std::as_bytes( view ) );
                }
            gpu->ArgsEpoch = epoch;
        }
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassRenderer::CommitVarietyPools( RDG::Builder& graph )
    {
        if ( m_Frame.empty() )
            return BOOLSUCCESS; // nothing reads the pools this frame
        for ( BufferPool* pool : { &m_ParamsPool, &m_ChunksPool, &m_SegmentTablesPool, &m_FeedbackPool } )
            if ( const Common::BoolResultStr committed = pool->Commit( graph ); !committed )
                return committed;
        // After the commits: their grow copies run first, each upload writes its own range after them.
        const uint64_t chunksEpoch = m_ChunksPool.Epoch();
        const uint64_t tableEpoch  = m_SegmentTablesPool.Epoch();
        // GRASS-CULL-COST-4 (UE GPU Scene: the primitives' uploads gathered into one scatter a frame, not a copy
        // each): every variety's params land in the pool's host image, and the span the frame's records cover goes
        // up in ONE upload - one Copy pass, not a pass (and a write-after-write barrier) per variety. The span's
        // other words are the image's: the last params uploaded to them, so a record outside the frame is written
        // what it already holds.
        uint64_t paramsLo = UINT64_MAX;
        uint64_t paramsHi = 0u;
        for ( const VarietyGpu* gpu : m_Frame )
        {
            paramsLo = std::min( paramsLo, gpu->Params.Offset );
            paramsHi = std::max( paramsHi, gpu->Params.Offset + sizeof( GrassParamsGpu ) );
        }
        if ( m_ParamsImage.size() * sizeof( uint32_t ) < paramsHi )
            m_ParamsImage.resize( paramsHi / sizeof( uint32_t ), 0u );
        for ( VarietyGpu* gpu : m_Frame )
        {
            std::copy( gpu->ParamsWords.begin(), gpu->ParamsWords.end(),
                       m_ParamsImage.begin() +
                            static_cast<std::ptrdiff_t>( gpu->Params.Offset / sizeof( uint32_t ) ) );
            if ( gpu->ChunksEpoch != 0u && gpu->ChunksEpoch != chunksEpoch && gpu->Chunks.Bytes != 0u )
            {
                // A remade chunks pool held none of the build's chunks: empty ones this frame, the tile pool
                // made anew from the next (its tiles built again).
                gpu->ChunkInit.assign( gpu->Chunks.Bytes / 4u, 0u );
                if ( gpu->ChunkInit.size() > 2u )
                {
                    gpu->ChunkInit[0] = gpu->ChunkRoom;
                    gpu->ChunkInit[2] = gpu->ChunkRoom;
                }
                gpu->TilePoolMade    = false;
                gpu->TileWalkSettled = false;
            }
            if ( !gpu->ChunkInit.empty() )
            {
                const std::span<const uint32_t> words( gpu->ChunkInit.data(), gpu->ChunkInit.size() );
                graph.QueueBufferUpload( m_ChunksPool.Ref(), gpu->Chunks.Offset, std::as_bytes( words ) );
                gpu->ChunkInit.clear();
                gpu->ChunkInit.shrink_to_fit(); // a pool's chunks are uploaded once, not kept on the host
            }
            gpu->ChunksEpoch = chunksEpoch;
            if ( gpu->TilePoolEpoch != tableEpoch && !gpu->TileSegments.empty() )
            {
                m_SegmentTableScratch.clear();
                for ( const uint32_t index : gpu->TileSegments )
                    m_SegmentTableScratch.push_back( m_TileSegments[index].Address );
                const std::span<const uint64_t> table( m_SegmentTableScratch.data(),
                                                       m_SegmentTableScratch.size() );
                graph.QueueBufferUpload( m_SegmentTablesPool.Ref(), gpu->TilePool.Offset, std::as_bytes( table ) );
            }
            gpu->TilePoolEpoch = tableEpoch;
        }
        const std::span<const uint32_t> params(
             m_ParamsImage.data() + static_cast<std::ptrdiff_t>( paramsLo / sizeof( uint32_t ) ),
             static_cast<size_t>( ( paramsHi - paramsLo ) / sizeof( uint32_t ) ) );
        graph.QueueBufferUpload( m_ParamsPool.Ref(), paramsLo, std::as_bytes( params ) );
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic::System
