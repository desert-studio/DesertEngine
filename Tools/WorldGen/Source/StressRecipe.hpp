#pragma once

// STRESS RECIPE (WP-STRESS-FLY): what the stress64 preset places, read from <project>/WorldStress.json - the
// content list lives in the project, the mechanism names none (as WorldCorpus.json for the corpus preset).
// Parsed by Tools/WorldGen/Source/StressRecipe.cpp; the file is written by the content package.
//
// WorldStress.json:
// {
//   "Landscape": { "Material": "<key>", "Layers": { "Dirt": "<key>", "Grass": "<key>", "Dry": "<key>" },
//                  "TilesPerSide": 32, "QuadsPerTile": 255, "SpacingCm": 800, "NoiseHeightCm": 3000 },
//   "City":  { "Prefab": "<key .deprefab, RuntimeBehavior Partitioned>", "BlockCm": 75000,
//              "RectCm": [minX, minZ, maxX, maxZ], "FlattenMarginCm": 5000 },
//   "Field": { "RectCm": [minX, minZ, maxX, maxZ], "Meadow": ["<foliage type key>", ...],
//              "Trees": ["<foliage type key>", ...] },
//   "Fixtures": { "FlyerScript": "<key .lua>", "FlyerStartCm": [x, y, z],
//                 "ProbeMesh": "<key .stmesh>", "ProbeCm": [x, z] },
//   "Partition": { "CellCm": 25600, "LoadingRangeCm": 76800 }
// }
// Fixed entity ids (scenario contract): flyer 9100001, probe 9100002.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Common/Core/ResultStr.hpp>

namespace Desert::Tools::WorldGen
{
    inline constexpr const char* kStressRecipeFileName = "WorldStress.json";
    inline constexpr uint64_t    kStressFlyerId        = 9100001;
    inline constexpr uint64_t    kStressProbeId        = 9100002;

    struct RectCm
    {
        int64_t MinX = 0, MinZ = 0, MaxX = 0, MaxZ = 0;
    };

    struct StressRecipe
    {
        std::string LandscapeMaterial;
        std::string DirtLayer, GrassLayer, DryLayer;
        int32_t     TilesPerSide  = 32;
        int32_t     QuadsPerTile  = 255;
        int32_t     SpacingCm     = 800;
        int32_t     NoiseHeightCm = 3000;

        std::string CityPrefab;
        int64_t     BlockCm = 75000;
        RectCm      City;
        int64_t     FlattenMarginCm = 5000;

        RectCm                   Field;
        std::vector<std::string> Meadow;
        std::vector<std::string> Trees;

        std::string            FlyerScript;
        std::array<int64_t, 3> FlyerStartCm{};
        std::string            ProbeMesh;
        std::array<int64_t, 2> ProbeCm{};

        int64_t PartitionCellCm      = 25600;
        int64_t PartitionLoadRangeCm = 76800;
    };

    // Refuses a missing file, a missing key, an empty content key, a rect outside the landscape extent, a city rect
    // that is not a whole number of blocks: errors as values, no default content.
    [[nodiscard]] Common::ResultStr<StressRecipe> ReadStressRecipe( const std::string& projectDir );

    // Bytes the generated scene will take on disk (tiles + external entities), for the free-space refusal.
    [[nodiscard]] uint64_t ProjectedStressBytes( const StressRecipe& recipe );
} // namespace Desert::Tools::WorldGen
