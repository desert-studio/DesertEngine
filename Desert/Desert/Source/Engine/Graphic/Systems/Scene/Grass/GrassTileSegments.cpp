// GrassRenderer's tile cache (GRASS-TILE-*, GRASS-VRAM-BUDGET-1): the tile pool's segments, the tile table and
// words, the tile feedback and UpdateTiles' walk.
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
#include <Engine/Graphic/Systems/Scene/Grass/GrassRowBudget.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassTileLevels.hpp>

namespace Desert::Graphic::System
{
    using namespace GrassDetail;

    uint64_t GrassRenderer::TilePoolBytes( const VarietyGpu* const except ) const
    {
        uint64_t segments = m_TileSegmentCount;
        if ( except != nullptr )
            segments -= static_cast<uint64_t>( except->TileSegments.size() );
        return segments * kGrassTileSegmentBytes;
    }

    uint64_t GrassRenderer::TilePoolCap() const
    {
        // Keyed by the rows the view holds (RowBudgetQuality, LOOK-1208 D3), never by the reach a setting asks.
        return TilePoolCeilingRecords( RowBudgetQuality( m_Quality ) ) * kGrassTileRecordBytes;
    }

    void GrassRenderer::DeclareTilePoolBudget()
    {
        const uint64_t desired = TilePoolCap();
        const uint64_t minimum = desired;
        uint64_t       held    = 0u;
        for ( const TileSegment& segment : m_TileSegments )
            if ( segment.Buffer )
                held += kGrassTileSegmentBytes;
        const std::array<uint64_t, 3> declared{ minimum, desired, held };
        if ( declared == m_TilePoolDeclared )
            return;
        m_TilePoolBudget.Declare( minimum, desired, held );
        m_TilePoolDeclared = declared;
    }

    bool GrassRenderer::TakeTileSegment( uint32_t& index )
    {
        ReclaimTileSegments();
        if ( m_FreeTileSegments.empty() )
        {
            m_TileSegments.emplace_back();
            m_FreeTileSegments.push_back( static_cast<uint32_t>( m_TileSegments.size() - 1u ) );
        }
        const uint32_t taken   = m_FreeTileSegments.back();
        TileSegment&   segment = m_TileSegments[taken];
        if ( !segment.Buffer )
        {
            segment.Buffer = ShaderResources::StorageBuffer::CreateDeviceLocal(
                 "GrassTilePool", static_cast<uint32_t>( kGrassTileSegmentBytes ), 14 );
            if ( !segment.Buffer )
            {
                LOG_ERROR( "[Grass] a tile pool segment was not made; its pool is made anew next frame" );
                return false;
            }
            const Common::ResultStr<uint64_t> address = segment.Buffer->GetDeviceAddress();
            if ( !address )
            {
                LOG_ERROR( "[Grass] a tile pool segment has no device address; its pool is made anew next "
                           "frame: {}",
                           address.GetError() );
                segment.Buffer.reset();
                return false;
            }
            segment.Address = address.GetValue();
        }
        m_FreeTileSegments.pop_back();
        segment.Held = true;
        ++m_TileSegmentCount;
        index = taken;
        return true;
    }

    void GrassRenderer::ReleaseTileSegments( VarietyGpu& gpu )
    {
        const uint64_t frame = ::Desert::Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        for ( const uint32_t index : gpu.TileSegments )
        {
            m_TileSegments[index].Held = false;
            m_TileSegments[index].Ref  = {};
            m_RetiredTileSegments.Park( index, frame );
        }
        m_TileSegmentCount -= static_cast<uint64_t>( gpu.TileSegments.size() );
        gpu.TileSegments.clear();
    }

    void GrassRenderer::ReclaimTileSegments()
    {
        const ::Desert::Engine::FrameManager& frames = ::Desert::Engine::FrameManager::GetInstance();
        m_DueTileSegments.clear();
        m_RetiredTileSegments.TakeDue( frames.GetAbsoluteFrameCount(), frames.GetMaxFramesInFlight(),
                                       m_DueTileSegments );
        m_FreeTileSegments.insert( m_FreeTileSegments.end(), m_DueTileSegments.begin(), m_DueTileSegments.end() );
    }

    void GrassRenderer::TrimTileSegments()
    {
        ReclaimTileSegments();
        // As a pool's own segments were before CPU-GRASS-POOL-2: a released buffer is deleted once no frame in
        // flight holds it. The index stays free and takes a new buffer when a pool grows.
        for ( const uint32_t index : m_FreeTileSegments )
        {
            TileSegment& segment = m_TileSegments[index];
            segment.Buffer.reset();
            segment.Address = 0u;
            segment.Import  = RDG::ExternalBuffer{};
        }
    }

    bool GrassRenderer::ImportTileSegments( RDG::Builder& graph )
    {
        for ( TileSegment& segment : m_TileSegments )
        {
            segment.Ref = {};
            if ( !segment.Held )
                continue;
            if ( const Common::BoolResultStr imported = Renderer::ImportBuffer( segment.Buffer, segment.Import );
                 !imported )
            {
                LOG_ERROR( "[Grass] a tile pool segment is not in the frame graph; no tile pass or cull runs this "
                           "frame: {}",
                           imported.GetError() );
                return false;
            }
            segment.Ref = graph.RegisterExternal( segment.Import, "GrassTilePool" );
        }
        return true;
    }

    void GrassRenderer::DeclareTileSegments( RDG::PassBuilder& pass, const RDG::Access access ) const
    {
        for ( const TileSegment& segment : m_TileSegments )
        {
            if ( !segment.Held )
                continue;
            if ( access == RDG::Access::StorageWrite )
                pass.Write( segment.Ref, access );
            else
                pass.Read( segment.Ref, access );
        }
    }

    bool GrassRenderer::EnsureTileFeedback( VarietyGpu& gpu )
    {
        if ( gpu.FeedbackSlot == kNoFeedbackSlot )
            gpu.FeedbackSlot = m_TileFeedbackSlots++;
        if ( m_TileFeedback && gpu.FeedbackSlot < m_TileFeedbackRoom )
            return true;
        // Twice the slots handed out, so a scene's varieties arriving one by one remake it a few times at most.
        constexpr uint32_t kLeastSlots = 64u;
        const uint32_t     room        = std::max( kLeastSlots, m_TileFeedbackSlots * 2u );
        m_TileFeedbackRoom             = 0u;
        m_TileFeedback                 = ShaderResources::StorageBuffer::CreateReadback( "GrassTileFeedback",
                                                                                         room * kGrassTileFeedbackWords * 4u, 13 );
        if ( !m_TileFeedback )
        {
            LOG_ERROR( "[Grass] the tile feedback ({} varieties) was not made; no tile is built this frame",
                       room );
            return false;
        }
        m_TileFeedbackRoom = room;
        // The frames in flight's reports were in the old buffer: a build that ran out of pages there would go
        // unseen, its tile holding none, so every pool is made anew (its tiles built again).
        for ( auto& [key, other] : m_Varieties )
        {
            other.TilePoolMade    = false;
            other.TileWalkSettled = false;
        }
        return true;
    }

    void GrassRenderer::CommitTileWords( RDG::Builder& graph )
    {
        if ( m_FrameTileFree.empty() && m_FrameTileBuild.empty() )
            return; // no tile pass reads or writes the words this frame
        const Common::BoolResultStr committed = m_TileWordsPool.Commit( graph );
        if ( committed && m_TileWordsPool.Epoch() == m_TileWordsEpoch )
            return; // every held range kept its words (a grown pool's were copied over)
        // The words held were not carried: only a pool Init writes this frame (in m_FrameTileFree, PoolFresh)
        // has words; every other variety's pool is made anew next frame, and no tile pass of it runs on this one.
        const auto initialising = [this]( const VarietyGpu& gpu ) noexcept
        {
            if ( !gpu.PoolFresh )
                return false;
            return std::find( m_FrameTileFree.begin(), m_FrameTileFree.end(), &gpu ) != m_FrameTileFree.end();
        };
        if ( !committed )
        {
            LOG_ERROR( "[Grass] the tile pool words are not in the frame graph; no tile pass runs this frame: {}",
                       committed.GetError() );
            for ( auto& [key, gpu] : m_Varieties )
                gpu.TilePoolMade = false;
            m_FrameTileFree.clear();
            m_FrameTileBuild.clear();
            return;
        }
        m_TileWordsEpoch = m_TileWordsPool.Epoch();
        for ( auto& [key, gpu] : m_Varieties )
            if ( !initialising( gpu ) )
                gpu.TilePoolMade = false;
        std::erase_if( m_FrameTileFree, [&]( const VarietyGpu* gpu ) { return !initialising( *gpu ); } );
        std::erase_if( m_FrameTileBuild, [&]( const VarietyGpu* gpu ) { return !initialising( *gpu ); } );
    }

    void GrassRenderer::CommitTileTable( RDG::Builder& graph )
    {
        m_TileTableRef    = {};
        m_TileFeedbackRef = {};
        if ( m_FrameTileFree.empty() && m_FrameTileBuild.empty() )
            return;
        const auto            entries = static_cast<uint32_t>( m_TileTableImage.size() );
        Common::BoolResultStr done    = BOOLSUCCESS;
        if ( !m_TileFeedback )
            done = Common::MakeError( "the tile feedback was not made" );
        if ( done && ( !m_TileTable || m_TileTableRoom < entries ) )
        {
            // This frame's entries (MEM-BUDGET2 D12: no reserve; per frame in flight, written whole every tile
            // frame: nothing in it is kept).
            const uint32_t room = std::max( entries, 64u );
            m_TileTable         = ShaderResources::StorageBuffer::Create(
                 "GrassTileTable", room * static_cast<uint32_t>( sizeof( glm::uvec4 ) ), 12 );
            m_TileTableRoom = 0u;
            if ( !m_TileTable )
                done = Common::MakeFormattedError( "the tile table ({} entries) was not made", room );
            else
                m_TileTableRoom = room;
        }
        if ( done )
            done = m_TileTable->SetData( m_TileTableImage.data(),
                                         entries * static_cast<uint32_t>( sizeof( glm::uvec4 ) ) );
        if ( done )
            done = Renderer::ImportBuffer( m_TileTable, m_TileTableImport );
        if ( done )
            done = Renderer::ImportBuffer( m_TileFeedback, m_TileFeedbackImport );
        if ( !done )
        {
            // No tile pass this frame; a new pool next frame builds the varieties' tiles again.
            LOG_ERROR( "[Grass] the tile table is not in the frame graph; no tile is built this frame: {}",
                       done.GetError() );
            for ( VarietyGpu* gpu : m_FrameTileFree )
                gpu->TilePoolMade = false;
            for ( VarietyGpu* gpu : m_FrameTileBuild )
                gpu->TilePoolMade = false;
            m_FrameTileFree.clear();
            m_FrameTileBuild.clear();
            return;
        }
        m_TileTableRef    = graph.RegisterExternal( m_TileTableImport, "GrassTileTable" );
        m_TileFeedbackRef = graph.RegisterExternal( m_TileFeedbackImport, "GrassTileFeedback" );
        // A fresh pool's Init pass runs this frame (every fresh pool frees: m_FrameTileFree).
        for ( VarietyGpu* gpu : m_FrameTileFree )
            if ( gpu->PoolFresh )
                gpu->TilePoolMade = true;
    }

    namespace
    {
        // UpdateTiles' walk: a tile the walk stops at (kept, built, freed into), and a tile no change splits
        // above.
        constexpr int32_t kTileLeaf     = -2;
        constexpr int32_t kNoTileChange = -1;
        // A tile's fate in the walk: kept as it is, a leaf built now, or split into its four children.
        enum class TileFate : uint8_t
        {
            Keep,
            Leaf,
            Split,
        };
    } // namespace

    bool GrassRenderer::UpdateTiles( VarietyGpu& gpu, std::vector<uint32_t> placement, std::vector<uint32_t> thin,
                                     const glm::vec2 eye, const float cell, const float radius, const float stray )
    {
        static_assert( kGrassTileCells == 1u << kGrassTileSideDigits,
                       "GrassTileLevels.hpp's level-0 tile is GrassDetail's kGrassTileCells" );
        const float side = static_cast<float>( kGrassTileCells ) * cell;
        // The dense radius as the frame draws it (GrassParamsGpu::Cull.x): the level a tile may be built at reads
        // it (GrassTileLevelFits).
        const float startCull = std::bit_cast<float>( thin[0] );
        // THE POOL'S SLOTS (GRASS-REACH-SLOTS): the most resident tiles of every level together - the count the
        // view's slot budget bounds (AssignRowBudgets), from the same function.
        const uint64_t     slotsWanted     = GrassTileLevelSlots( startCull, radius, stray, side );
        constexpr uint64_t kSlotsAddressed = uint64_t{ kGrassTileSlotMask } + 1u;
        if ( slotsWanted > kSlotsAddressed )
        {
            LOG_ERROR(
                 "[Grass] a variety's tile pool wants {} slots, past the {} a tile table entry addresses; no "
                 "tile is built",
                 slotsWanted, kSlotsAddressed );
            return false;
        }
        const auto slots     = static_cast<uint32_t>( slotsWanted );
        const auto levelSide = [side]( const uint32_t level ) { return GrassTileLevelSideCm( side, level ); };
        // A level's ring side (VarietyGpu::TileRings): its span, or one cell for a level no tile within the radius
        // can be built at (GrassTileLevelUsed) - the walk still asks it for residents on the way down.
        const auto ringSideOf = [&]( const uint32_t level ) -> uint32_t
        {
            return GrassTileLevelUsed( level, startCull, radius )
                        ? GrassTileLevelSpan( level, startCull, radius, stray, side )
                        : 1u;
        };
        // The nearest an instance of the level-@p level tile (x, z) can lie to the eye on the ground (its 3D
        // distance is at least that).
        const auto nearestOf = [&]( const uint32_t level, const int32_t x, const int32_t z )
        {
            const float     sideL = levelSide( level );
            const glm::vec2 lo    = glm::vec2( static_cast<float>( x ), static_cast<float>( z ) ) * sideL - stray;
            const glm::vec2 hi    = lo + ( sideL + 2.0f * stray );
            return glm::length( glm::max( glm::max( lo - eye, eye - hi ), glm::vec2( 0.0f ) ) );
        };
        // THE WALK (GRASS-REACH-SLOTS; a geometry clipmap's quadtree, Ghost of Tsushima's tiles): from the
        // coarsest level's tiles about the eye down, depth first - a tile none of whose instances can lie within
        // the radius is passed; @p visit( node, nearest ) decides the rest: kTileLeaf stops there, anything else
        // walks the four children with it as their Owner. It reads the eye's place alone, never the view's
        // direction: turning the camera builds nothing.
        std::vector<TileNode>& nodes = m_TileNodes;
        const auto             walk  = [&]( auto&& visit )
        {
            constexpr uint32_t top      = kGrassTileMaxLevel;
            const float        sideTop  = levelSide( top );
            const auto         reachTop = static_cast<int32_t>( std::ceil( ( radius + stray ) / sideTop ) );
            const auto         topX     = static_cast<int32_t>( std::floor( eye.x / sideTop ) );
            const auto         topZ     = static_cast<int32_t>( std::floor( eye.y / sideTop ) );
            nodes.clear();
            for ( int32_t z = topZ - reachTop; z <= topZ + reachTop; ++z )
                for ( int32_t x = topX - reachTop; x <= topX + reachTop; ++x )
                    nodes.push_back( { x, z, top, kNoTileChange } );
            while ( !nodes.empty() )
            {
                const TileNode node = nodes.back();
                nodes.pop_back();
                const float nearest = nearestOf( node.Level, node.X, node.Z );
                if ( nearest > radius )
                    continue;
                const int32_t owner = visit( node, nearest );
                // A level-0 tile always fits its level (GrassTileLevelFits): it has no children to walk.
                if ( owner == kTileLeaf || node.Level == 0u )
                    continue;
                for ( int32_t j = 0; j < 2; ++j )
                    for ( int32_t i = 0; i < 2; ++i )
                        nodes.push_back( { 2 * node.X + i, 2 * node.Z + j, node.Level - 1u, owner } );
            }
        };

        // THE POOL'S FEEDBACK (UE: a component's instance buffer holds what its builder produced): TileFeedback,
        // FramesInFlight frames old, says a build of this pool generation ran out of pages - its tile holds none.
        // A copy is cleared once read, so a frame that builds nothing leaves no stale word.
        // CPU-GRASS-POOL-2: the variety's words of the shared feedback (EnsureTileFeedback handed them out).
        bool ranOut = false;
        if ( m_TileFeedback && gpu.FeedbackSlot < m_TileFeedbackRoom )
        {
            constexpr uint32_t                            feedbackBytes = kGrassTileFeedbackWords * 4u;
            const uint32_t                                at            = gpu.FeedbackSlot * feedbackBytes;
            std::array<uint32_t, kGrassTileFeedbackWords> read{};
            if ( const auto got = m_TileFeedback->ReadBack( read.data(), feedbackBytes, at ); !got.IsSuccess() )
            {
                LOG_ERROR( "[Grass] the tile pool's feedback was not read back: {}", got.GetError() );
            }
            else if ( read != std::array<uint32_t, kGrassTileFeedbackWords>{} )
            {
                ranOut = read[0] == gpu.PoolGeneration && read[1] != 0u;
                const std::array<uint32_t, kGrassTileFeedbackWords> cleared{};
                if ( const auto wrote = m_TileFeedback->SetData( cleared.data(), feedbackBytes, at );
                     !wrote.IsSuccess() )
                {
                    LOG_ERROR( "[Grass] the tile pool's feedback was not cleared: {}", wrote.GetError() );
                }
            }
        }
        // THE POOL'S SIZE (GRASS-TILE-2, GRASS-REACH-SLOTS): the pages the walk's leaves hold. A level-L tile
        // built for the nearest b keeps the cells whose fade draw beats the field's share there
        // (GrassFieldShare.glslh GrassFieldShareAt: (S / b)^2 past StartCullDistance S, UE's fade to nothing over
        // the last 15 % of EndCullDistance E, the screen-width floor). The draw is stratified
        // (GrassTileLevels.hpp), so that is a count, not a mean with deviations: GrassTileLevelRecords at full
        // layer weight, in whole pages. The leaves are the walk's as the levels' law places them (each tile at the
        // level its builtFor fits), the pool holds them in whole segments (THE POOL'S GROWTH below).
        // TURN-CPU-SETUP-1: the bound and the walk below read only the walk's inputs (VarietyGpu::TileWalkKey);
        // the same inputs give the same bound, and - after a walk that changed no tile - the same table.
        const std::array<uint32_t, 8> walkKey{ std::bit_cast<uint32_t>( eye.x ),
                                               std::bit_cast<uint32_t>( eye.y ),
                                               std::bit_cast<uint32_t>( cell ),
                                               std::bit_cast<uint32_t>( radius ),
                                               std::bit_cast<uint32_t>( stray ),
                                               thin[0],
                                               thin[1],
                                               thin[2] };
        const bool                    sameWalk = gpu.TileBoundKnown && gpu.TileWalkKey == walkKey;
        if ( !sameWalk )
        {
            const float endCull    = std::bit_cast<float>( thin[1] );
            const float floorReach = std::bit_cast<float>( thin[2] );
            // The fade's reach: the last kGrassFieldFadeReach (GrassFieldShare.glslh, 0.15) of EndCullDistance,
            // the generator's GrassFieldFade - this bound counts what that fade keeps, so the two shares agree.
            constexpr float kFieldFadeReach = 0.15f;
            const float     fadeReach       = kFieldFadeReach * endCull;
            const auto      thinShare       = []( const float distance, const float from )
            { return from > 0.0f ? std::min( 1.0f, from * from / std::max( distance * distance, 1.0f ) ) : 1.0f; };
            uint32_t bound = 0u;
            walk(
                 [&]( const TileNode& node, const float nearest ) -> int32_t
                 {
                     const float built = GrassTileBuiltFor( nearest, levelSide( node.Level ) );
                     if ( !GrassTileLevelFits( node.Level, built, startCull ) )
                         return kNoTileChange;
                     const float faded = std::clamp(
                          ( built - ( endCull - fadeReach ) ) / std::max( fadeReach, 1.0f ), 0.0f, 1.0f );
                     const float share = std::min( thinShare( built, startCull ) * ( 1.0f - faded ),
                                                   thinShare( built, floorReach ) );
                     bound += ( GrassTileLevelRecords( share, node.Level ) + kGrassTilePageRecords - 1u ) /
                              kGrassTilePageRecords;
                     return kTileLeaf;
                 } );
            gpu.TileBound      = bound;
            gpu.TileWalkKey    = walkKey;
            gpu.TileBoundKnown = true;
        }
        // THE POOL'S GROWTH (GRASS-VRAM-BUDGET-1; UE: a pooled buffer grows by pages inside its pool's budget -
        // r.Streaming.PoolSize against VK_EXT_memory_budget - and never holds two full copies): the pool holds the
        // bound in whole segments of kGrassTileSegmentPages pages, each its own buffer, and grows by appending
        // segments - nothing is copied, no tile is built again, nothing is released (the old doubling made a new
        // pool and owed the old one's deletion for FramesInFlight frames). A build that ran out of pages (the
        // bound counts the leaves where the law places them; the walk's hysteresis keeps some built nearer) grows
        // it by a segment and resets it on the same buffers: every tile is built again, as the tiles that found no
        // page hold none. It never passes its room (every slot's tile at its most pages) nor the tile pools'
        // ceiling (TilePoolCap, MEM-BUDGET2 D10): a pool held there keeps its pages, and a build that finds none
        // stays unbuilt (logged once). A new placement, grid or more slots make the pool anew.
        const bool     fresh = !gpu.TilePoolMade || gpu.PlacementKey != placement || gpu.TileSide != side ||
                          slots > gpu.TileSlots;
        const uint32_t poolSlots = fresh ? slots : gpu.TileSlots;
        const uint32_t room      = SegmentPages( poolSlots * kGrassTileMostPages );
        const uint32_t held  = fresh ? 0u : gpu.TilePages;
        uint32_t       pages = std::max( held, gpu.TileBound );
        if ( ranOut )
            pages = std::max( pages, held + kGrassTileSegmentPages );
        pages = std::min( SegmentPages( pages ), room );
        if ( pages > held )
        {
            const uint64_t others = TilePoolBytes( &gpu );
            const uint64_t cap    = TilePoolCap();
            const uint64_t fits   = cap > others ? ( cap - others ) / kGrassTilePageBytes : 0u;
            const auto     most   = static_cast<uint32_t>(
                 std::min<uint64_t>( fits / kGrassTileSegmentPages * kGrassTileSegmentPages, pages ) );
            if ( most < pages )
            {
                if ( !gpu.TilePoolCapped )
                {
                    LOG_INFO( "[Grass] a variety's tile pool is held at {} of the {} pages it wants: the tile pools "
                              "hold {:.0f} MB of their {:.0f} MB ceiling (the Foliage tier's records, held whatever "
                              "the video memory grants); builds that find no page stay unbuilt",
                              std::max( held, most ), pages, static_cast<double>( others ) / ( 1024.0 * 1024.0 ),
                              static_cast<double>( cap ) / ( 1024.0 * 1024.0 ) );
                }
                gpu.TilePoolCapped = true;
                // A new pool holds one segment at least: it is what its nearest tiles build in.
                const uint32_t least = fresh ? kGrassTileSegmentPages : 0u;
                pages                = std::max( { held, most, least } );
            }
            else
            {
                gpu.TilePoolCapped = false;
            }
        }
        const bool reset = !fresh && ranOut && pages > held;
        gpu.PoolFresh    = fresh || reset;
        if ( gpu.PoolFresh )
        {
            gpu.TileWalkSettled = false; // every tile is built again: no table is kept
            for ( std::vector<VarietyGpu::ResidentTile>& ring : gpu.TileRings )
                for ( VarietyGpu::ResidentTile& tile : ring )
                    tile.Held = false;
            gpu.FreeSlots.clear();
            gpu.TilePoolMade   = false; // this frame's Init pass writes the words first (AddFrame, TilePoolMade)
            gpu.PoolGeneration = gpu.PoolGeneration + 1u == 0u ? 1u : gpu.PoolGeneration + 1u;
        }
        if ( fresh )
        {
            gpu.TileSlots    = slots;
            gpu.TileRoom     = room;
            gpu.TileSide     = side;
            gpu.TilePages    = 0u;
            gpu.PlacementKey = std::move( placement );
            // CPU-GRASS-POOL-2: each level's ring holds that level's residents about the eye - the band one of
            // them is kept in and a tile more a side for the rounding of floor( eye / side )
            // (GrassTileLevelSpan, VarietyGpu::TileRings); a level no tile can be built at holds one cell.
            for ( uint32_t level = 0u; level <= kGrassTileMaxLevel; ++level )
            {
                gpu.TileRingSides[level] = ringSideOf( level );
                gpu.TileRings[level].assign( static_cast<std::size_t>( gpu.TileRingSides[level] ) *
                                                  gpu.TileRingSides[level],
                                             VarietyGpu::ResidentTile{} );
            }
            // GRASS-TILE-3 / GRASS-VIEW-LAW-1: the segments and the pool's words live in video memory,
            // device-local storage buffers the GPU alone writes (StorageBuffer::CreateDeviceLocal): kept across
            // graphs and frames, read by address where a pass covers many varieties. The old words are released
            // once no frame in flight holds them; the segments go back to the shared ones (CPU-GRASS-POOL-2), the
            // words are a range of the shared words pool (CPU-GRASS-POOL-3; this frame's Init writes them) - the
            // one held when its size is unchanged (MEM-BUDGET2 D12, BufferPool::Allocate), as are the table and
            // the chunks (written whole this frame).
            ReleaseTileSegments( gpu );
            gpu.ChunkInit.clear();
            const auto releaseRanges = [this, &gpu]
            {
                m_SegmentTablesPool.Release( gpu.TilePool );
                m_TileWordsPool.Release( gpu.TileWords );
                m_ChunksPool.Release( gpu.Chunks );
            };
            const uint64_t wordBytes =
                 ( 1u + static_cast<uint64_t>( room ) + static_cast<uint64_t>( slots ) * kGrassTileHeaderWords ) * 4u;
            if ( wordBytes > UINT32_MAX )
            {
                LOG_ERROR( "[Grass] a variety's tile pool words ({} bytes) exceed a storage buffer's 4 GB; no tile is "
                           "built",
                           wordBytes );
                releaseRanges();
                return false;
            }
            // CPU-GRASS-POOL-7: the segment table is a range of the shared tables pool, written whole by
            // CommitVarietyPools (TilePoolEpoch 0: not yet).
            const uint64_t tableBytes =
                 std::max<uint64_t>( room / kGrassTileSegmentPages, 1u ) * sizeof( uint64_t );
            gpu.TilePoolEpoch         = 0u;
            if ( !m_SegmentTablesPool.Allocate( gpu.TilePool, tableBytes ) )
                LOG_ERROR( "[Grass] the segment tables pool would pass a storage buffer's 4 GB; the variety's "
                           "table ({} bytes) was not handed out",
                           tableBytes );
            if ( !m_TileWordsPool.Allocate( gpu.TileWords, wordBytes ) )
                LOG_ERROR( "[Grass] the tile pool words pool would pass a storage buffer's 4 GB; the variety's "
                           "words ({} bytes) were not handed out",
                           wordBytes );
            // GRASS-VIEW-LAW-1, THE CHUNKS (Common/GrassVarietyRows.glslh, the chunk contract): the build's
            // chunks, one per tile slot and cluster - a fresh buffer's are empty, Free empties a freed slot's, Init
            // a reset pool's. The rows the view law writes are the lists' (REGRESS-CACHE-1: sized by the
            // capacities, made with the id lists).
            const uint64_t chunkCount = static_cast<uint64_t>( slots ) * kGrassTileClusters;
            // FPS-GRASS-CULL-GPU2: the tiles' nodes follow the chunks' room, one per slot (the upload's zeros:
            // empty).
            const uint64_t chunkWords =
                 kChunkHeaderWords + chunkCount * kChunkWords + static_cast<uint64_t>( slots ) * kTileNodeWords;
            if ( chunkWords * 4u > UINT32_MAX )
            {
                LOG_ERROR( "[Grass] a variety's chunks ({}) exceed a storage buffer's 4 GB; no tile is built",
                           chunkCount );
                releaseRanges();
                return false;
            }
            // CPU-GRASS-POOL-7: a range of the shared chunks pool; its words (ChunkInit) are uploaded by
            // CommitVarietyPools before any pass of the frame reads them.
            std::vector<uint32_t>& chunks = gpu.ChunkInit;
            chunks.assign( static_cast<size_t>( chunkWords ), 0u );
            gpu.ChunkRoom   = static_cast<uint32_t>( chunkCount );
            chunks[0]       = gpu.ChunkRoom;
            chunks[2]       = gpu.ChunkRoom;
            gpu.ChunksEpoch = 0u;
            if ( !m_ChunksPool.Allocate( gpu.Chunks, chunks.size() * 4u ) )
            {
                LOG_ERROR( "[Grass] the chunks pool would pass a storage buffer's 4 GB; the variety's chunks ({}) "
                           "were not handed out",
                           chunkCount );
                chunks.clear();
            }
        }
        if ( gpu.TilePool.Bytes == 0u || gpu.TileWords.Bytes == 0u || gpu.Chunks.Bytes == 0u )
        {
            LOG_ERROR( "[Grass] a variety's tile pool, pool words or chunks were not made; its pool is made anew "
                       "next frame" );
            gpu.TilePoolMade    = false;
            gpu.TileWalkSettled = false;
            return false;
        }
        // The segments the pool grows by, appended; each one's address goes into the table past the earlier ones,
        // which no frame in flight reads (its pages lie in the segments it had). A growth that is not a reset adds
        // its pages to the stack in this frame's Free pass (TileGrowFrom).
        gpu.TileGrowFrom = held;
        for ( std::size_t s = gpu.TileSegments.size(); s < pages / kGrassTileSegmentPages; ++s )
        {
            uint32_t index = 0u;
            if ( !TakeTileSegment( index ) )
            {
                gpu.TilePoolMade    = false;
                gpu.TileWalkSettled = false;
                return false;
            }
            // Held by the pool from here: a failed table write leaves it to the pool's next ReleaseTileSegments.
            gpu.TileSegments.push_back( index );
            gpu.TilePoolEpoch = 0u; // the table is written anew (CommitVarietyPools)
        }
        gpu.TilePages = static_cast<uint32_t>( gpu.TileSegments.size() ) * kGrassTileSegmentPages;
        if ( gpu.PoolFresh )
        {
            // Every page is free from the Init pass; nothing is grown on top of it.
            gpu.TileGrowFrom = gpu.TilePages;
            for ( uint32_t s = gpu.TileSlots; s > 0u; --s )
                gpu.FreeSlots.push_back( s - 1u );
        }
        // Another lens or Foliage quality thins by other distances: every tile keeps drawing until rebuilt.
        if ( gpu.ThinKey != thin )
        {
            for ( std::vector<VarietyGpu::ResidentTile>& ring : gpu.TileRings )
                for ( VarietyGpu::ResidentTile& tile : ring )
                    tile.Stale = tile.Stale || tile.Held;
            gpu.ThinKey = std::move( thin );
        }
        // TURN-CPU-SETUP-1: the same inputs as the last walk, which freed and built nothing in this pool - so the
        // resident tiles, their slots and their BuiltNear are what that walk read: it frees none, builds none
        // (every tile it wants still has no slot: dropped again) and culls the same tiles in the same order. Its
        // table stands as written (the header, no frees, no builds, TileCulls tiles nearest first); nothing is
        // uploaded for it (AddFrame writes the table only on a frame that frees or builds). GRASS-CUT-SETTLE D3:
        // never while the build quota is latched (TileBuildQuota) - short tiles are still being built, and the
        // walk that latches or drops it runs every frame until none is left.
        if ( sameWalk && !gpu.PoolFresh && gpu.TileWalkSettled && gpu.TileBuildQuota == 0u )
        {
            gpu.TileFrees  = 0u;
            gpu.TileBuilds = 0u;
            m_Settling     = m_Settling || gpu.TilePending;
            m_FrameDropped.Tiles += gpu.TilesDropped;
            return true;
        }
        // The table: the header, the slots freed (the tiles past the radius by more than a tile of their level -
        // the band keeps the eye's sway from freeing and rebuilding one - and the changes' frees), the builds, the
        // tiles culled. CPU-GRASS-POOL-2: the rings' cells are walked in place (dense arrays, no hashing); a tile
        // is found by its cell of its level's ring, which holds its coordinates.
        gpu.TileEntries.assign( 1u, glm::uvec4( gpu.PoolGeneration, 0u, 0u, 0u ) );
        const auto freeTile = [&gpu]( VarietyGpu::ResidentTile& tile )
        {
            gpu.TileEntries.push_back( glm::uvec4( tile.Slot, 0u, 0u, 0u ) );
            gpu.FreeSlots.push_back( tile.Slot );
            tile.Held = false;
        };
        // A level whose span the walk's inputs widened (a longer radius, a wider dense radius) takes a wider ring;
        // its residents are placed again, none built again.
        for ( uint32_t level = 0u; level <= kGrassTileMaxLevel; ++level )
        {
            const uint32_t ringSide = ringSideOf( level );
            if ( ringSide <= gpu.TileRingSides[level] )
                continue;
            std::vector<VarietyGpu::ResidentTile> moved = std::move( gpu.TileRings[level] );
            gpu.TileRings[level].assign( static_cast<std::size_t>( ringSide ) * ringSide,
                                         VarietyGpu::ResidentTile{} );
            gpu.TileRingSides[level] = ringSide;
            for ( const VarietyGpu::ResidentTile& tile : moved )
            {
                if ( !tile.Held )
                    continue;
                VarietyGpu::ResidentTile& at = gpu.TileRings[level][RingCell( tile.X, tile.Z, ringSide )];
                // Never expected (the wider ring holds what the narrower one did); should a resident sit there,
                // its slot is freed rather than leaked with the tile it held.
                if ( at.Held )
                    freeTile( at );
                at = tile;
            }
        }
        for ( uint32_t level = 0u; level <= kGrassTileMaxLevel; ++level )
        {
            const float band = radius + levelSide( level );
            for ( VarietyGpu::ResidentTile& tile : gpu.TileRings[level] )
            {
                tile.Seen = false;
                if ( tile.Held && nearestOf( level, tile.X, tile.Z ) > band )
                    freeTile( tile );
            }
        }
        const auto residentAt = [&gpu]( const uint32_t level, const int32_t x,
                                        const int32_t z ) -> VarietyGpu::ResidentTile*
        {
            VarietyGpu::ResidentTile& tile = gpu.TileRings[level][RingCell( x, z, gpu.TileRingSides[level] )];
            if ( tile.Held && tile.X == x && tile.Z == z )
                return &tile;
            return nullptr;
        };
        // A tile's fate (GRASS-REACH-SLOTS): a resident built for no farther than the eye stands, under this
        // thinning, is kept; otherwise the tile is a leaf when its level fits the distance it would be built for
        // now (GrassTileLevelFits), and splits into its children when it does not. The hysteresis is the law's:
        // four children merge once their parent fits, a parent splits once the eye is nearer than it was built
        // for and its level no longer fits.
        const auto fateOf = [&]( const TileNode& node, const float nearest,
                                 const VarietyGpu::ResidentTile* resident ) -> TileFate
        {
            if ( resident != nullptr && !resident->Stale && nearest >= resident->BuiltNear )
                return TileFate::Keep;
            const float built = GrassTileBuiltFor( nearest, levelSide( node.Level ) );
            return GrassTileLevelFits( node.Level, built, startCull ) ? TileFate::Leaf : TileFate::Split;
        };

        // THE CHANGES (UE grass.MaxCreatePerFrame; a clipmap's ring update): the walk's leaves that are not
        // resident as they are. A split frees a resident and builds the leaves under it, a merge builds a leaf and
        // frees the residents under it, a new leaf builds one, a rebuild in place frees and builds one slot - the
        // tiles that draw short of what the view keeps (missing, stale, nearer than built for, of a level that no
        // longer fits). A kept tile that holds several times the instances it needs (past twice what it was built
        // for) is rebuilt in place with what the quota leaves. Each change runs whole on one frame or waits, so
        // the residents never overlap, and a tile mended keeps drawing until its whole change runs.
        std::vector<TileChange>&      changes      = m_TileChanges;
        std::vector<TileChangeBuild>& changeBuilds = m_TileChangeBuilds;
        std::vector<TileChangeFree>&  changeFrees  = m_TileChangeFrees;
        std::vector<TileLeafKey>&     leafKeys     = m_TileLeafKeys;
        changes.clear();
        changeBuilds.clear();
        changeFrees.clear();
        leafKeys.clear();
        const auto openChange = [&]( const float nearest, const bool mends )
        {
            changes.push_back(
                 TileChange{ nearest, static_cast<uint32_t>( changeBuilds.size() ), 0u, 0u, 0u, mends } );
            return static_cast<int32_t>( changes.size() - 1u );
        };
        // The walk is depth first: a split's leaves are walked one after another, so its builds are one run.
        const auto addBuild = [&]( const int32_t change, const TileNode& node, const float nearest )
        {
            changeBuilds.push_back( TileChangeBuild{ node.X, node.Z, node.Level, nearest } );
            TileChange& owner = changes[static_cast<std::size_t>( change )];
            ++owner.Builds;
            owner.Nearest = std::min( owner.Nearest, nearest );
        };
        const auto addFree = [&]( const int32_t change, VarietyGpu::ResidentTile& tile )
        { changeFrees.push_back( TileChangeFree{ static_cast<uint32_t>( change ), &tile, tile.X, tile.Z } ); };
        walk(
             [&]( const TileNode& node, const float nearest ) -> int32_t
             {
                 VarietyGpu::ResidentTile* resident = residentAt( node.Level, node.X, node.Z );
                 if ( resident != nullptr )
                     resident->Seen = true;
                 switch ( fateOf( node, nearest, resident ) )
                 {
                     case TileFate::Keep:
                         if ( nearest > 2.0f * ( resident->BuiltNear + levelSide( node.Level ) ) )
                         {
                             const int32_t change = openChange( nearest, false );
                             addFree( change, *resident );
                             addBuild( change, node, nearest );
                         }
                         return kTileLeaf;
                     case TileFate::Leaf:
                         if ( node.Owner != kNoTileChange )
                         {
                             addBuild( node.Owner, node, nearest ); // a leaf of a split
                             return kTileLeaf;
                         }
                         {
                             const int32_t change = openChange( nearest, true );
                             if ( resident != nullptr )
                                 addFree( change, *resident ); // rebuilt in place
                             else
                                 leafKeys.push_back(
                                      TileLeafKey{ node.Level, node.X, node.Z, static_cast<uint32_t>( change ) } );
                             addBuild( change, node, nearest );
                         }
                         return kTileLeaf;
                     case TileFate::Split:
                         if ( resident == nullptr )
                             return node.Owner;
                         {
                             const int32_t change = openChange( nearest, true );
                             addFree( change, *resident );
                             return change;
                         }
                 }
                 return kTileLeaf;
             } );
        // THE MERGES: a resident the walk did not reach lies in the band past the radius, or under a new leaf the
        // walk stopped at - its ancestors' fates, from the coarsest level down, find that leaf, whose change frees
        // it.
        if ( !leafKeys.empty() )
        {
            const auto keyLess = []( const TileLeafKey& a, const TileLeafKey& b )
            { return std::tie( a.Level, a.X, a.Z ) < std::tie( b.Level, b.X, b.Z ); };
            std::sort( leafKeys.begin(), leafKeys.end(), keyLess );
            for ( uint32_t level = 0u; level < kGrassTileMaxLevel; ++level )
                for ( VarietyGpu::ResidentTile& tile : gpu.TileRings[level] )
                {
                    if ( !tile.Held || tile.Seen )
                        continue;
                    for ( uint32_t up = kGrassTileMaxLevel; up > level; --up )
                    {
                        // An arithmetic shift: the ancestor's index rounds down for a negative tile too.
                        const TileNode ancestor{ tile.X >> ( up - level ), tile.Z >> ( up - level ), up,
                                                 kNoTileChange };
                        const float    nearest = nearestOf( up, ancestor.X, ancestor.Z );
                        if ( nearest > radius )
                            break;
                        const TileFate fate =
                             fateOf( ancestor, nearest, residentAt( up, ancestor.X, ancestor.Z ) );
                        if ( fate == TileFate::Split )
                            continue;
                        if ( fate == TileFate::Leaf )
                        {
                            const TileLeafKey key{ up, ancestor.X, ancestor.Z, 0u };
                            const auto found = std::lower_bound( leafKeys.begin(), leafKeys.end(), key, keyLess );
                            if ( found != leafKeys.end() && !keyLess( key, *found ) )
                                addFree( static_cast<int32_t>( found->Change ), tile );
                        }
                        break;
                    }
                }
        }
        std::sort( changeFrees.begin(), changeFrees.end(),
                   []( const TileChangeFree& a, const TileChangeFree& b ) { return a.Change < b.Change; } );
        for ( uint32_t f = 0u; f < static_cast<uint32_t>( changeFrees.size() ); ++f )
        {
            TileChange& change = changes[changeFrees[f].Change];
            if ( change.Frees == 0u )
                change.FirstFree = f;
            ++change.Frees;
        }
        // The short changes first, nearest first; the rest take what the quota leaves (GRASS-CUT-SETTLE D3).
        std::sort( changes.begin(), changes.end(), []( const TileChange& a, const TileChange& b )
                   { return a.Short != b.Short ? a.Short : a.Nearest < b.Nearest; } );
        // A change's frees that still hold the resident the walk found (a cell a never-expected collision took
        // since is not freed twice); the slots it takes past them.
        const auto heldFrees = [&]( const TileChange& change )
        {
            int64_t still = 0;
            for ( uint32_t f = change.FirstFree; f < change.FirstFree + change.Frees; ++f )
            {
                const TileChangeFree& freed = changeFrees[f];
                still += freed.Tile->Held && freed.Tile->X == freed.X && freed.Tile->Z == freed.Z ? 1 : 0;
            }
            return still;
        };
        // shortBuildable: the short changes' builds a coming frame CAN run - each one's frees give it slots, the
        // free slots the rest (a change that finds too few is dropped below).
        uint32_t shortBuildable = 0u;
        {
            auto freeSlots = static_cast<int64_t>( gpu.FreeSlots.size() );
            for ( const TileChange& change : changes )
            {
                if ( !change.Short )
                    break;
                const int64_t taken = static_cast<int64_t>( change.Builds ) - heldFrees( change );
                if ( taken > freeSlots )
                    continue;
                freeSlots -= taken;
                shortBuildable += change.Builds;
            }
        }
        // THE LATCH (VarietyGpu::TileBuildQuota): a jump of the eye raises it to ceil(short / kGrassSettleFrames),
        // it holds while any short tile is left - each frame builds at least a kGrassSettleFrames-th of the short
        // tiles the largest jump left, so they are gone within kGrassSettleFrames frames of the last one - and it
        // falls to none with them, the walking quota (kGrassTileBuildsPerFrame) again.
        if ( shortBuildable == 0u )
            gpu.TileBuildQuota = 0u;
        else
            gpu.TileBuildQuota =
                 std::max( gpu.TileBuildQuota, ( shortBuildable + kGrassSettleFrames - 1u ) / kGrassSettleFrames );
        const std::size_t quota = std::max( kGrassTileBuildsPerFrame, gpu.TileBuildQuota );
        // GRASS-STABLE (UE grass.MaxCreatePerFrame; Nanite: past the fixed capacity is dropped, never waited for):
        // a change that mends a short tile settles the view (InstancesSettling) only while a coming frame CAN run
        // it - its frees and the free slots give its builds a slot each - and this frame's quota has not reached
        // it. A change with too few slots is dropped and its builds counted (TilesDropped), never waited for: the
        // pool's slots are the field's ceiling. A change runs whole within the quota (the frame's first always
        // runs), so the gate clears within kGrassSettleFrames frames of the eye's last jump.
        bool                     pending = false;
        uint32_t                 dropped = 0u;
        std::vector<glm::uvec4>& builds  = m_TileBuildScratch;
        builds.clear();
        for ( const TileChange& change : changes )
        {
            const int64_t taken = static_cast<int64_t>( change.Builds ) - heldFrees( change );
            if ( taken > static_cast<int64_t>( gpu.FreeSlots.size() ) )
            {
                dropped += change.Builds;
                continue;
            }
            if ( !builds.empty() && builds.size() + change.Builds > quota )
            {
                pending = pending || change.Short;
                continue;
            }
            // The change's frees go into the table before its builds: a slot freed is taken in the same frame.
            for ( uint32_t f = change.FirstFree; f < change.FirstFree + change.Frees; ++f )
            {
                const TileChangeFree& freed = changeFrees[f];
                if ( freed.Tile->Held && freed.Tile->X == freed.X && freed.Tile->Z == freed.Z )
                    freeTile( *freed.Tile );
            }
            for ( uint32_t b = change.FirstBuild; b < change.FirstBuild + change.Builds; ++b )
            {
                const TileChangeBuild&    build = changeBuilds[b];
                VarietyGpu::ResidentTile& tile =
                     gpu.TileRings[build.Level][RingCell( build.X, build.Z, gpu.TileRingSides[build.Level] )];
                // Never expected (the ring's span covers the level's residents); should a resident still sit here,
                // its slot is freed rather than leaked with the tile it held.
                if ( tile.Held )
                    freeTile( tile );
                tile.X         = build.X;
                tile.Z         = build.Z;
                tile.Slot      = gpu.FreeSlots.back();
                tile.Held      = true;
                tile.Stale     = false;
                tile.BuiltNear = GrassTileBuiltFor( build.Nearest, levelSide( build.Level ) );
                gpu.FreeSlots.pop_back();
                builds.push_back( glm::uvec4( GrassPackTileBuild( tile.Slot, build.Level ),
                                              static_cast<uint32_t>( build.X ), static_cast<uint32_t>( build.Z ),
                                              std::bit_cast<uint32_t>( tile.BuiltNear ) ) );
            }
        }
        gpu.TileFrees  = static_cast<uint32_t>( gpu.TileEntries.size() - 1u );
        gpu.TileBuilds = static_cast<uint32_t>( builds.size() );
        gpu.TileEntries.insert( gpu.TileEntries.end(), builds.begin(), builds.end() );
        // The tiles culled, every level's, nearest first (GRASS-TILE-2): the cull's groups run in about that
        // order, so the full list - and the camera's, which keeps its order - holds the field front to back, and
        // the depth prepass and the GBuffer reject the far blades behind the near ones early. GRASS-TILE-4: not
        // the band past the radius the residents keep - none of a tile there lies within it (an instance's
        // distance from the eye is at least nearestOf), and the cull runs a group per cluster of every tile it is
        // given.
        std::vector<std::pair<float, uint32_t>>& culled = m_TileCullScratch;
        culled.clear();
        for ( uint32_t level = 0u; level <= kGrassTileMaxLevel; ++level )
            for ( const VarietyGpu::ResidentTile& tile : gpu.TileRings[level] )
            {
                if ( !tile.Held )
                    continue;
                const float nearest = nearestOf( level, tile.X, tile.Z );
                if ( nearest <= radius )
                    culled.emplace_back( nearest, tile.Slot );
            }
        std::sort( culled.begin(), culled.end() );
        for ( const auto& [nearest, slot] : culled )
            gpu.TileEntries.push_back( glm::uvec4( slot, 0u, 0u, 0u ) );
        gpu.TileCulls = static_cast<uint32_t>( culled.size() );
        if ( gpu.PoolFresh || gpu.TileFrees != 0u || gpu.TileBuilds != 0u )
            ++gpu.TileVersion;
        // The next frame keeps this table while the walk's inputs stay (TileWalkSettled): only a walk that changed
        // no tile walks to itself again.
        gpu.TileWalkSettled = !gpu.PoolFresh && gpu.TileFrees == 0u && gpu.TileBuilds == 0u;
        gpu.TilePending     = pending;
        gpu.TilesDropped    = dropped;
        m_Settling          = m_Settling || pending;
        m_FrameDropped.Tiles += dropped;
        return true;
    }
} // namespace Desert::Graphic::System
