#pragma once

// THE RECIPE READER'S SECOND DOOR AND ITS PRESET ARITHMETIC (WP-STRESS-FLY), beside the contract
// (StressRecipe.hpp). One reader parses both recipe files a project may hold: <project>/WorldStress.json (the
// stress64 presets, every section) and <project>/WorldLandscape.json (the landscape presets, the Landscape and
// Field sections only). The generator names no content: the material, layers and foliage types of a generated
// landscape are the project's file, never constants in this tool.

#include "StressRecipe.hpp"

#include <Common/Core/ResultStr.hpp>

#include <string>

namespace Desert::Tools::WorldGen
{
    inline constexpr const char* kLandscapeRecipeFileName = "WorldLandscape.json";

    // <projectDir>/WorldLandscape.json through the same reader as ReadStressRecipe: Landscape and Field are
    // required, City / Fixtures / Partition are refused (a section the preset would not read is a statement
    // nobody honours). The returned recipe's city, fixture and partition fields are left at their zero values.
    [[nodiscard]] Common::ResultStr<StressRecipe> ReadLandscapeRecipe( const std::string& projectDir );

    // The checks ReadStressRecipe applies after the parse, for a recipe a preset has reshaped (stress64-smoke):
    // rects inside the landscape extent, a whole number of city blocks, positive sizes, non-empty keys.
    [[nodiscard]] Common::BoolResultStr ValidateStressRecipe( const StressRecipe& recipe );

    // The suite-sized twin of a stress recipe (stress64-smoke): @p tilesPerSide landscape tiles a side, the
    // @p blocksPerSide x @p blocksPerSide city blocks of the recipe's grid nearest the world centre, the field
    // clipped to the smaller extent, the fixtures pulled inside it. Validated as the full recipe is.
    [[nodiscard]] Common::ResultStr<StressRecipe>
    ShrinkStressRecipe( const StressRecipe& recipe, int32_t tilesPerSide, int32_t blocksPerSide );

    // Edge of the square landscape a recipe states, in centimetres: TilesPerSide x QuadsPerTile x SpacingCm.
    [[nodiscard]] int64_t LandscapeExtentCm( const StressRecipe& recipe );
} // namespace Desert::Tools::WorldGen
