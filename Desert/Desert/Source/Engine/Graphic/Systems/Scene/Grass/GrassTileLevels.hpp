#pragma once

// THE GRASS TILES' LEVELS (GRASS-REACH-SLOTS; Ghost of Tsushima's grass tiles: a farther tile is twice as wide and
// holds the same number of blades; a geometry clipmap's rings).
//
// A variety's world grid is cut into tiles of kGrassTileCells x kGrassTileCells cells (level 0). A tile of level L
// covers 2^L x 2^L level-0 tiles - 32 x 2^L cells a side - and holds the same 32 x 32 threads, pages, clusters,
// chunks and header as a level-0 tile: each of its threads owns a block of 2^L x 2^L cells and places the one
// cell of the block the thinning keeps longest.
//
// That cell exists because the fade draw is hierarchical (GrassGenerate.shader, the stratified draw): the draw of
// a cell is the 16-bit integer k = sum over l = 1 .. kGrassFadeDigits of r_l x 4^(kGrassFadeDigits - l), where r_l
// (0..3) is the rank of the cell's level-(l-1) block among the four level-(l-1) blocks of its level-l block (a
// level-l block is 2^l x 2^l cells, aligned to the world grid). The record stores k as its unorm16 (k / 65535).
// A share s <= 4^-L keeps only cells with r_1 .. r_L == 0, and every block of 2^L x 2^L cells holds exactly one
// such cell. So a level-L tile built where the field's share is at most 4^-L holds exactly the records the
// level-0 tiles under it would hold, and the per-record cull (GrassCull.shader) reads no level at all.
//
// The share falls as (StartCull / d)^2 past the dense radius (GrassFieldShare.glslh; the screen-width floor and
// the fade to EndCullDistance only lower it), so level L fits a tile built for a distance of at least
// StartCull x 2^L. Each level is therefore a ring of about 3 pi (StartCull / side)^2 tiles, whatever the reach:
// the slots grow with the logarithm of the reach, as the rows do (GrassDistanceLaw.hpp), not with its square.
//
// One owner of: the level a tile may be built at, a level tile's side, the distance it is built for, the records
// it can hold, the slots and the ring spans a variety's pool needs, and how a build entry of the tile table
// carries the level. Shader side: GRASS_TILE_LEVEL_SHIFT, GRASS_TILE_MAX_LEVEL and GRASS_FADE_DIGITS are these
// constants, passed as shader constants beside GRASS_TILE_SEGMENT_PAGES (GrassLayout.hpp).

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Desert::Graphic::System
{
    /// The coarsest level: a tile of 64 x 64 level-0 tiles.
    inline constexpr std::uint32_t kGrassTileMaxLevel = 6u;
    /// The base-4 digits of the fade draw: 4^8 values, the record's unorm16.
    inline constexpr std::uint32_t kGrassFadeDigits = 8u;
    /// A level-0 tile's side is 2^5 cells (GrassDetail::kGrassTileCells; UpdateTiles asserts it).
    inline constexpr std::uint32_t kGrassTileSideDigits = 5u;
    /// A tile is built for its nearest distance less a tile and this share of the distance, so walking towards
    /// it rebuilds it every eighth of the way, not every frame.
    inline constexpr float kGrassTileBuiltSlack = 0.125f;
    /// A build entry of the tile table: x = slot | level << kGrassTileLevelShift (y, z: the tile's index in
    /// tiles of its level; w: the bits of the distance it is built for). Free and cull entries hold the slot alone.
    inline constexpr std::uint32_t kGrassTileLevelShift = 24u;
    inline constexpr std::uint32_t kGrassTileSlotMask   = ( 1u << kGrassTileLevelShift ) - 1u;
    inline constexpr double        kGrassTileDiagonal   = 1.41421356237309504880;

    static_assert( kGrassTileMaxLevel <= kGrassFadeDigits, "a level needs a digit of the fade draw" );
    static_assert( kGrassTileSideDigits <= kGrassFadeDigits, "a tile's cells are told apart by the draw's digits" );
    static_assert( kGrassTileMaxLevel < ( 1u << ( 32u - kGrassTileLevelShift ) ), "the level fits the entry's top bits" );

    [[nodiscard]] constexpr std::uint32_t GrassPackTileBuild( const std::uint32_t slot,
                                                              const std::uint32_t level ) noexcept
    {
        return ( slot & kGrassTileSlotMask ) | ( level << kGrassTileLevelShift );
    }
    [[nodiscard]] constexpr std::uint32_t GrassTileEntrySlot( const std::uint32_t entry ) noexcept
    {
        return entry & kGrassTileSlotMask;
    }
    [[nodiscard]] constexpr std::uint32_t GrassTileEntryLevel( const std::uint32_t entry ) noexcept
    {
        return entry >> kGrassTileLevelShift;
    }

    /// The side (cm) of a level-@p level tile of a variety whose level-0 tile is @p sideCm wide.
    [[nodiscard]] constexpr float GrassTileLevelSideCm( const float sideCm, const std::uint32_t level ) noexcept
    {
        return sideCm * static_cast<float>( 1u << level );
    }

    /// The distance a tile whose nearest instance lies @p nearestCm from the eye is built for; @p levelSideCm is
    /// the side of the tile's own level. The tile draws short once the eye is nearer than this.
    [[nodiscard]] inline float GrassTileBuiltFor( const float nearestCm, const float levelSideCm ) noexcept
    {
        return std::max( 0.0f, nearestCm - levelSideCm - kGrassTileBuiltSlack * nearestCm );
    }

    /// True when a tile built for @p builtForCm may be of level @p level: the share there is at most 4^-level.
    /// @p startCullCm is the variety's dense radius as the frame draws it (StartCullDistance through the Foliage
    /// quality, the dense share and the lens: GrassParamsGpu::Cull.x); 0 states no thinning - level 0 only.
    [[nodiscard]] constexpr bool GrassTileLevelFits( const std::uint32_t level, const float builtForCm,
                                                     const float startCullCm ) noexcept
    {
        return level == 0u ||
               ( level <= kGrassTileMaxLevel && startCullCm > 0.0f &&
                 builtForCm >= startCullCm * static_cast<float>( 1u << level ) );
    }

    /// True when some tile within @p radiusCm of the eye can be of level @p level.
    [[nodiscard]] constexpr bool GrassTileLevelUsed( const std::uint32_t level, const float startCullCm,
                                                     const float radiusCm ) noexcept
    {
        return level == 0u || ( level <= kGrassTileMaxLevel && startCullCm > 0.0f &&
                                startCullCm * static_cast<float>( 1u << level ) <= radiusCm );
    }

    /// The most records a level-@p level tile holds when built where the field keeps @p share (min of the kept
    /// and the floor shares, GrassFieldShareAt) at full layer weight. The draw is stratified, so this is a count,
    /// not a mean with deviations: the cells of a tile whose draw k satisfies k / 65535 < share.
    [[nodiscard]] inline std::uint32_t GrassTileLevelRecords( const float share, const std::uint32_t level ) noexcept
    {
        const std::uint32_t above  = kGrassFadeDigits - kGrassTileSideDigits; // digits a level-0 tile shares
        const std::uint32_t spare  = level < above ? above - level : 0u;      // digits the whole tile shares
        const std::uint32_t repeat = level > above ? level - above : 0u;      // blocks of the tile per draw: 4^repeat
        const double        kept   = std::clamp( static_cast<double>( share ), 0.0, 1.0 ) * 65535.0;
        const double        steps  = std::floor( kept / static_cast<double>( 1u << ( 2u * spare ) ) ) + 1.0;
        const double        cells  = static_cast<double>( 1u << ( 2u * kGrassTileSideDigits ) );
        return static_cast<std::uint32_t>( std::min( steps * static_cast<double>( 1u << ( 2u * repeat ) ), cells ) );
    }

    /// The farthest (cm, the tile's nearest instance from the eye) a resident level-@p level tile lies: the band
    /// of one tile past the radius, or - below the coarsest level - where its parent fits its own level (the four
    /// children are then merged into it), one parent tile of travel later, and a child's diagonal past the
    /// parent's nearest point.
    [[nodiscard]] inline double GrassTileLevelOuterCm( const std::uint32_t level, const float startCullCm,
                                                       const float radiusCm, const float sideCm ) noexcept
    {
        const double side  = static_cast<double>( sideCm ) * static_cast<double>( 1u << level );
        double       outer = static_cast<double>( radiusCm ) + side;
        if ( level < kGrassTileMaxLevel && startCullCm > 0.0f )
        {
            const double parentSide = 2.0 * side;
            const double parentNear =
                 ( static_cast<double>( startCullCm ) * static_cast<double>( 1u << ( level + 1u ) ) + parentSide ) /
                 ( 1.0 - static_cast<double>( kGrassTileBuiltSlack ) );
            outer = std::min( outer, parentNear + parentSide + kGrassTileDiagonal * side );
        }
        return outer;
    }

    /// The side, in tiles of level @p level, of the square about the eye's tile of that level which holds every
    /// resident tile of the level (their instances stray up to @p strayCm from their cells) and one tile more a
    /// side: the level's ring (VarietyGpu's residents are found by their cell of it).
    [[nodiscard]] inline std::uint32_t GrassTileLevelSpan( const std::uint32_t level, const float startCullCm,
                                                           const float radiusCm, const float strayCm,
                                                           const float sideCm ) noexcept
    {
        const double side  = static_cast<double>( sideCm ) * static_cast<double>( 1u << level );
        const double outer = GrassTileLevelOuterCm( level, startCullCm, radiusCm, sideCm );
        const auto   reach = static_cast<std::int64_t>( std::ceil( ( outer + static_cast<double>( strayCm ) ) / side ) ) + 1;
        return static_cast<std::uint32_t>( 2 * reach + 1 );
    }

    /// THE SLOTS A VARIETY'S POOL HOLDS: the most resident tiles of every level together. A level's residents do
    /// not overlap and lie between the distance their level fits from (their BuiltNear is at least
    /// startCull x 2^level) and GrassTileLevelOuterCm, so they are at most that annulus's area - widened by a
    /// tile's diagonal and the stray - over a tile's. Both the pool (GrassRenderer::UpdateTiles) and the view's
    /// slot budget (GrassRenderer::AssignRowBudgets) count with this one function.
    [[nodiscard]] inline std::uint64_t GrassTileLevelSlots( const float startCullCm, const float radiusCm,
                                                            const float strayCm, const float sideCm ) noexcept
    {
        constexpr double kPi   = 3.14159265358979323846;
        std::uint64_t    slots = 0u;
        for ( std::uint32_t level = 0u; level <= kGrassTileMaxLevel; ++level )
        {
            if ( !GrassTileLevelUsed( level, startCullCm, radiusCm ) )
                break;
            const double side  = static_cast<double>( sideCm ) * static_cast<double>( 1u << level );
            const double inner =
                 level == 0u ? 0.0 : static_cast<double>( startCullCm ) * static_cast<double>( 1u << level );
            const double reach = GrassTileLevelOuterCm( level, startCullCm, radiusCm, sideCm ) +
                                 kGrassTileDiagonal * side + 2.0 * static_cast<double>( strayCm );
            slots += static_cast<std::uint64_t>( std::ceil( kPi * ( reach * reach - inner * inner ) / ( side * side ) ) );
        }
        return slots;
    }
} // namespace Desert::Graphic::System
