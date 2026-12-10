#pragma once

// LOOK-1208 D3, THE QUALITY THE VIEW'S ROWS ARE PAID AT (UE r.Nanite.MaxVisibleClusters: one capacity per view,
// whatever reach a setting asks): the view's row budget (GrassDetail::ViewRowBudget) and the tile pools' ceiling
// keyed by it (GrassDetail::TilePoolCeilingRecords) pay for the Foliage tier's density over at most the authored
// reach - a CullDistanceScale above 1 asks for reach, never for rows. The reach a frame draws is then the largest
// the rows pay for (GrassDistanceLaw.hpp GrassReachForRowBudget, GrassRenderer::AssignRowBudgets): an asked 400 %
// at High keeps High's 4 194 304 rows (256 MB) and draws a shorter field, where the budget scaled by the asked
// reach squared made 67 108 863 rows, a storage buffer's 4 GB, and drew none (scn-1208-202817).

#include <Engine/Graphic/Systems/Scene/Grass/GrassFieldLens.hpp>

#include <algorithm>

namespace Desert::Graphic::System::GrassDetail
{
    /// The Foliage quality whose rows the view holds: @p asked with its CullDistanceScale at most 1 (the asset as
    /// authored, GrassQuality) and its dense radius whole (DenseShare 1: the budget pays for the asked law; a
    /// frame's shorter dense radius is what the budget buys, GrassRenderer::AssignRowBudgets). Below 1 (the Low
    /// and Medium tiers) the rows shrink with the reach, as they did.
    [[nodiscard]] inline GrassQuality RowBudgetQuality( const GrassQuality& asked ) noexcept
    {
        GrassQuality paid      = asked;
        paid.CullDistanceScale = std::min( paid.CullDistanceScale, 1.0f );
        paid.DenseShare        = 1.0f;
        return paid;
    }
} // namespace Desert::Graphic::System::GrassDetail
