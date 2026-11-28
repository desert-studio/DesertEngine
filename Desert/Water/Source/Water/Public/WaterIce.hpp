#pragma once
// CONTRACT (WATER-NEXTGEN): the ice of one water body. Authoring data (serialized inside WaterBodyData, package A),
// the sample both the query (A) and the renderer (B) derive from it, and the ONE mask function CPU and shader agree
// on (the shader twin: Editor/Resources/Shaders/Water/WaterInteractionContract.glslh WaterIceSample).
#include <glm/glm.hpp>

#include <cstdint>

namespace Desert::Water
{
    struct WaterIceData
    {
        float         Coverage    = 0.0f;    // 0 open water .. 1 a closed sheet; animated by gameplay / sequencer
        float         ThicknessCm = 20.0f;   // of the sheet and of every floe
        float         FloeSizeCm  = 400.0f;  // mean floe diameter (the cell)
        float         ShoreBiasCm = 3000.0f; // ice grows from the shore: full bias at the shoreline, none this far out
        std::uint32_t Seed        = 1;
    };

    struct WaterIceSample
    {
        float     Mask        = 0.0f; // 0 water, 1 ice
        float     ThicknessCm = 0.0f; // 0 where Mask is 0
        glm::vec2 FloeCentreXZ{ 0.0f }; // the cell centre: a floe heaves and tilts as one plate sampled there
    };

    // A cell (FloeSizeCm apart, jittered by Seed) is ice when hash(cell, Seed) < Coverage + shore bias, the bias
    // falling linearly from 1 - Coverage at the shoreline to 0 at ShoreBiasCm. Mask is 1 inside a cell and 0 in a
    // crack of 4 % of the cell size between two ice cells unless Coverage == 1 (a closed sheet has no open cracks).
    // Pure; the shader twin computes the same bits from the same numbers.
    [[nodiscard]] WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ,
                                             float shoreDistanceCm ) noexcept;
} // namespace Desert::Water
