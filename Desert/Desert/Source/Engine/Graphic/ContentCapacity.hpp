#pragma once

#include <algorithm>
#include <cstdint>

namespace Desert::Graphic
{
    // CONTENT CAPACITY (MEM-BUDGET5): THE ONE RULE BY WHICH A GPU STORE IS SIZED.
    //
    // A store (a buffer, a page, a staging block, an atlas) holds what the frame content needs plus one growth
    // step, in whole granules. It is made again at once when the content passes its capacity, and made smaller (or
    // released) when the content stayed under half of it for ShrinkFrames decisions in a row and its grown size is
    // smaller. Nothing else sizes a store: no page floor, no doubling, no quality-tier ceiling used as a size.
    //
    // The numbers of the rule belong to the store owner (a granule of TLAS rows is not a granule of staging bytes);
    // the arithmetic is here and only here. The rule is the one the TLAS storage ran on since MEM-BUDGET2 D15
    // (VulkanRayTracingScene.cpp GrownCapacity / ShrinksAfterUnderHalf), moved out of that file so that the upload
    // rings, the geometry pages and the frame-row buffers answer the same question the same way.
    //
    // The unit belongs to the owner too: bytes, rows, vertices, pages. Content and capacity of one state share one
    // unit.
    struct ContentCapacityRule
    {
        // Capacity is a whole number of granules. Never 0.
        uint64_t Granule = 1;
        // The growth step above the content: content / GrowthDivisor (8 = an eighth). 0 = no step: a store whose
        // content is known whole before it is made (a closure reserved in advance) takes exactly its content.
        uint32_t GrowthDivisor = 8;
        // Decisions in a row with the content under half of the capacity before the store is made smaller. One
        // decision is one frame of the store owner (a ring slot decides when its own frame comes round).
        uint32_t ShrinkFrames = 8;
        // false: an empty store keeps one granule (it is bound every frame: a TLAS row buffer).
        // true: an empty store is released to nothing (it is touched only when there is content: a staging block).
        bool ReleasesWhenEmpty = false;
    };

    // @p amount rounded up to a whole number of @p granule.
    [[nodiscard]] constexpr uint64_t GranuleCeil( const uint64_t amount, const uint64_t granule )
    {
        return ( amount + granule - 1u ) / granule * granule;
    }

    // The capacity a store of @p content is made at under @p rule.
    [[nodiscard]] constexpr uint64_t GrownCapacity( const uint64_t content, const ContentCapacityRule& rule )
    {
        if ( content == 0 && rule.ReleasesWhenEmpty )
            return 0;
        const uint64_t step = rule.GrowthDivisor == 0 ? 0 : content / rule.GrowthDivisor;
        return std::max( rule.Granule, GranuleCeil( content + step, rule.Granule ) );
    }

    enum class CapacityVerdict : uint8_t
    {
        Keep,    // the store stands as it is
        Grow,    // make it again at Capacity now: the content does not fit (or there is no store yet)
        Shrink,  // make it again at Capacity: the content stayed under half for ShrinkFrames decisions
        Release, // destroy it and hold nothing: the content stayed at zero for ShrinkFrames decisions
    };

    // What an owner keeps per store between decisions. Value-initialised = no store.
    struct ContentCapacityState
    {
        uint64_t Capacity    = 0;
        uint32_t FramesUnder = 0;
    };

    struct CapacityDecision
    {
        CapacityVerdict Verdict  = CapacityVerdict::Keep;
        uint64_t        Capacity = 0; // the capacity the store has after the owner acted on the verdict
    };

    // THE DECISION, once per frame of the store owner. @p content is what the frame needs (measured, not
    // budgeted); @p state is updated to the capacity decided, so the owner only has to act on the verdict:
    // Keep - nothing; Grow / Shrink - make the store again at Capacity; Release - destroy it. A store that cannot
    // be made again in place (it is read by frames in flight) is replaced and the old one goes to the deletion
    // queue: that is the mechanism of the owner, not of the rule.
    [[nodiscard]] constexpr CapacityDecision DecideCapacity( const uint64_t content, ContentCapacityState& state,
                                                             const ContentCapacityRule& rule )
    {
        const uint64_t wanted = GrownCapacity( content, rule );
        if ( content > state.Capacity || ( state.Capacity == 0 && wanted != 0 ) )
        {
            state = ContentCapacityState{ .Capacity = wanted, .FramesUnder = 0 };
            return { .Verdict = CapacityVerdict::Grow, .Capacity = wanted };
        }
        if ( content * 2u >= state.Capacity || wanted >= state.Capacity )
        {
            state.FramesUnder = 0;
            return { .Verdict = CapacityVerdict::Keep, .Capacity = state.Capacity };
        }
        if ( ++state.FramesUnder < rule.ShrinkFrames )
            return { .Verdict = CapacityVerdict::Keep, .Capacity = state.Capacity };
        state = ContentCapacityState{ .Capacity = wanted, .FramesUnder = 0 };
        return { .Verdict = wanted == 0 ? CapacityVerdict::Release : CapacityVerdict::Shrink, .Capacity = wanted };
    }

    namespace ContentCapacityDetail
    {
        // The behaviour of the rule, held at compile time: the TLAS numbers of MEM-BUDGET2 D15 (590848 rows of the
        // FIELD_Barn path-traced frame), a staging block that is released when nothing is staged, and a reserve
        // that takes exactly its content.
        [[nodiscard]] constexpr bool RuleHolds()
        {
            constexpr ContentCapacityRule rows{
                 .Granule = 1024, .GrowthDivisor = 8, .ShrinkFrames = 8, .ReleasesWhenEmpty = false };
            ContentCapacityState tlas;
            if ( DecideCapacity( 0, tlas, rows ).Capacity != 1024 )
                return false;
            if ( DecideCapacity( 590848, tlas, rows ).Verdict != CapacityVerdict::Grow || tlas.Capacity != 665600 )
                return false;
            if ( DecideCapacity( 600000, tlas, rows ).Verdict != CapacityVerdict::Keep )
                return false;
            for ( uint32_t frame = 0; frame + 1u < rows.ShrinkFrames; ++frame )
                if ( DecideCapacity( 1000, tlas, rows ).Verdict != CapacityVerdict::Keep )
                    return false;
            if ( DecideCapacity( 1000, tlas, rows ).Verdict != CapacityVerdict::Shrink || tlas.Capacity != 2048 )
                return false;

            constexpr uint64_t            MiB = 1024ull * 1024ull;
            constexpr ContentCapacityRule staging{
                 .Granule = MiB, .GrowthDivisor = 8, .ShrinkFrames = 2, .ReleasesWhenEmpty = true };
            ContentCapacityState block;
            if ( DecideCapacity( 0, block, staging ).Capacity != 0 )
                return false;
            if ( DecideCapacity( 5u * MiB, block, staging ).Capacity != 6u * MiB )
                return false;
            if ( DecideCapacity( 0, block, staging ).Verdict != CapacityVerdict::Keep )
                return false;
            if ( DecideCapacity( 0, block, staging ).Verdict != CapacityVerdict::Release || block.Capacity != 0 )
                return false;

            constexpr ContentCapacityRule exact{
                 .Granule = MiB, .GrowthDivisor = 0, .ShrinkFrames = 8, .ReleasesWhenEmpty = true };
            return GrownCapacity( 493u * MiB + 1u, exact ) == 494u * MiB;
        }
    } // namespace ContentCapacityDetail

    static_assert( ContentCapacityDetail::RuleHolds(), "the content capacity rule changed its answers" );
} // namespace Desert::Graphic
