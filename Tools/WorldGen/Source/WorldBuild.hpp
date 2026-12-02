#pragma once

// THE WORLD-SCALE SCENE, AS A PURE FUNCTION.
//
// WHY THIS EXISTS AT ALL. The largest scene this repository has ever held is 267 KB
// (MAT_ProbeGraphBatchStress.desce, 1024 cubes). Docs/World/PROGRAMME.md §1: on a scene that size not one
// of the problems the programme is about reproduces, so no improvement against them is measurable and no
// "done" is checkable. A world-scale scene is therefore the programme's INSTRUMENT, not its prize - it has
// to exist before step 2 can measure anything.
//
// WHY A TOOL AND NOT A SCRIPT. The file it writes has to be one the engine's loader accepts at the current
// schema step and one the engine's own saver would have written byte for byte - that second property is
// what SceneForeignKeys' corpus rule asserts about every .desce in the tree. The only way to hold both
// without a second statement of the format is to build Core::SceneSerialized and Assets::EntityData and
// let rfl write them, which is C++. A Python generator emitting JSON would be a fork of the format that
// nothing checks, which is exactly what Tools/SceneMigrator's own header forbids.
//
// PURE. No filesystem, no GPU, no AssetManager, no reflection registry - parameters and a material table
// in, a parsed tree out. That is what lets Desert/Tests/Tools/WorldSceneGenerator drive the same code the
// tool drives, over the same numbers, without an engine.

#include <Common/Content/AssetEnvelope.hpp>
#include <Engine/Core/Serialize/SceneFormat.hpp>
#include <LandscapeCore/Public/LandscapeData.hpp>
#include <Common/Core/ResultStr.hpp>

#include "StressRecipe.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Desert::WorldGen
{
    // One material the generated world may name. Both spellings, because that is what the engine's saver
    // writes and what MaterialIdentity's corpus rules check: the header GUID is the identity and the path is
    // the rename-visible fallback. Writing only the path would produce a file that GAINS a key the first
    // time the editor saves it, which breaks the round-trip identity above.
    struct MaterialRef
    {
        std::string Path; // e.g. "assets:Materials/CB_White.demat" - the content key, written into the scene as is
        std::string Guid; // the material's header GUID as text - what a scene's MaterialGuids states (SCNE 27)
    };

    // WHAT A WORLD IS, IN NUMBERS. Every length is an integer number of CENTIMETRES (1 world unit = 1 cm,
    // Common/Core/Units.hpp) and every count an integer, because both feed the exactness argument below.
    struct WorldSpec
    {
        std::string Name = "World";

        // Cells per side. The world is Cells x Cells cells and is SQUARE.
        int Cells = 32;

        // Cell edge. 25600 cm = 256 m is UE's own World Partition cell size in the measurement
        // Docs/World/01_streaming.md quotes, and the number a 768 m load radius was measured against
        // (~29 resident cells). Keeping it means our resident-set arithmetic is comparable with theirs.
        int CellSizeCm = 25600;

        // Buildings per cell. The ground tile is extra, so a cell costs PerCell + 1 entities.
        int PerCell = 48;

        uint64_t Seed = 1;

        // Corpus worlds only: cells per side of a DISTRICT, the square that shares one PropTheme. It has to be
        // wider than the loading range, or every theme is resident everywhere and nothing a flight passes is
        // ever released - which is what a per-cell theme measured (0 of 105 assets released on the first run).
        int DistrictCells = 1;
    };

    // One mesh a generated world may name, spelled the way a scene spells it: the path relative to the PROJECT
    // root (a tracked scene says `Cooked/Meshes/SkinProbe.skmesh`, `Content/Meshes/StaticProbe.stmesh`)
    // and the file's header GUID as text (SCNE 28). Read from the file by the caller, like MaterialRef, so the
    // generator never holds a second statement of an asset's identity.
    struct MeshRef
    {
        std::string Path;
        std::string Guid;
        bool        Skinned = false;
        // -Lo.y of the bounds the file's own Meta section states: the lift that puts the mesh's lowest point on
        // y = 0 at scale 1. From the file, because a probe authored around its centre and one authored at its
        // feet would otherwise sink into or float above the ground tile by a number nobody wrote down.
        float BaseLiftCm = 0.0f;
        // The top of those bounds (y, scale 1): with BaseLiftCm, the height a collider around the mesh needs.
        float HiYCm = 0.0f;
        // The ground footprint of those bounds (x and z, at scale 1): what keeps a jittered prop inside its slot,
        // so inside its tile, so on partition level 0.
        float LoXCm = 0.0f;
        float HiXCm = 0.0f;
        float LoZCm = 0.0f;
        float HiZCm = 0.0f;
    };

    // One thing a corpus cell may hold: a real mesh drawn with a real material.
    struct PropRef
    {
        MeshRef     Mesh;
        MaterialRef Material;
        // Whole percent, so the scale that reaches the file is a short exact decimal.
        int ScalePercent = 100;
    };

    // A THEME: the props one district of a corpus world is furnished from. Districts cycle through the themes
    // along both axes (from an offset the seed picks), so any straight flight crosses every theme in turn and
    // leaves each behind - which is what makes resident asset memory rise AND fall instead of saturating.
    struct PropTheme
    {
        std::string          Name;
        std::vector<PropRef> Props;
    };

    // What a generated world is made of, reported rather than recomputed by the caller.
    struct WorldStats
    {
        int     Entities    = 0; // every record in the file, fixtures included
        int     Cells       = 0;
        int     Buildings   = 0;
        int     CityBlocks  = 0; // stress worlds: prefab instance roots
        int     GroundTiles = 0;
        int     Props            = 0; // corpus props (themes non-empty), skinned ones included
        int     SkinnedProps     = 0;
        int     PropsOverhanging = 0; // corpus props whose footprint is wider than their slot (the tool refuses)
        int64_t ExtentCm    = 0; // edge of the square world
    };

    // THE GENERATOR. Deterministic: same spec and same material table give the same tree, on any machine
    // and in any build, and the tool's own --verify flag plus WorldSceneGenerator pin that.
    //
    // HOW DETERMINISM IS BOUGHT, because "use a seeded RNG" is not enough on its own:
    //
    //   * the generator does its own integer mixing (splitmix64) rather than <random>. The std
    //     distributions are implementation-defined - libc++ and libstdc++ disagree on the same seed - so a
    //     scene generated on this Mac and on the Windows target would differ, and the file is supposed to
    //     be the same MEASURING STICK on both.
    //   * every number that reaches the file is an integer count of centimetres or hundredths,
    //     divided at most by 100 or 2. The world is 2^23 cm across at the shipped preset, so every
    //     coordinate is exactly representable as a float and survives float -> double -> shortest-decimal
    //     with no rounding to disagree about. This is the same trap SettingsCanonical documents from the
    //     other side: a value that is not exactly representable has a TEXT that depends on who wrote it.
    //   * each cell is seeded from (Seed, cx, cz) alone, not from a stream advanced in iteration order. So
    //     a cell's contents do not depend on how many cells were generated before it - which keeps the
    //     file stable under a change of Cells, and is the property a per-cell regeneration would need.
    //
    // TWO KINDS OF WORLD, ONE LAYOUT. With @p themes empty a cell holds PerCell primitive-cube buildings (the
    // draw-call instrument). With themes, a cell draws one PropTheme and holds PerCell props from it - real
    // meshes, skinned and static, with textured and custom-shader materials from the tracked corpus: the
    // streaming-memory instrument (WP14), whose cells hold assets a cell departure can actually free.
    Core::SceneSerialized BuildWorld( const WorldSpec& spec, const std::vector<MaterialRef>& buildingMaterials,
                                      const MaterialRef& groundMaterial, const std::vector<PropTheme>& themes,
                                      const Common::Content::AssetGuid& guid, WorldStats& stats );

    // ---------------------------------------------------------------------------------------------------
    // THE LANDSCAPE WORLD (WG-1): a seeded New Landscape dressed with a real grass/foliage content set, the
    // instrument the grass and foliage measurements run on. Same purity as BuildWorld: numbers and content
    // identities in, a scene tree and the tiles' data out; the caller writes the tile files and the scene.
    // ---------------------------------------------------------------------------------------------------

    // A paint layer as the scene names it ({Guid, Path} relative to the assets root, the saver's spelling of an
    // AssetHandle) plus what its .delayerinfo states for the merge (LandscapeLayerRule).
    struct LandscapeLayerRef
    {
        std::string Guid;
        std::string Path;
        std::string LayerName;
        float       Hardness      = 0.5f;
        bool        NoWeightBlend = false;
    };

    // A foliage type as a ProceduralFoliage volume names it.
    struct FoliageTypeRef
    {
        std::string Guid;
        std::string Path;
    };

    struct LandscapeContent
    {
        MaterialRef                 Material; // the landscape material, written as its {Guid, Path} handle
        LandscapeLayerRef           Dirt;     // slopes
        LandscapeLayerRef           Grass;    // everywhere else: its GrassTypes grow around the camera
        LandscapeLayerRef           Dry;      // hollows
        std::vector<FoliageTypeRef> Meadow;   // first volume over the whole extent
        std::vector<FoliageTypeRef> Trees;    // second volume, its own seed
    };

    // Every length an integer number of centimetres (the determinism contract above).
    struct LandscapeWorldSpec
    {
        std::string Name          = "World Landscape";
        int         TilesPerSide  = 8;
        int         QuadsPerTile  = 255;
        int         SpacingCm     = 100;
        int         ZScale        = 4; // UE landscape Z scale: ZScale / 128 cm per height unit
        uint32_t    Seed          = 1u;
        int         NoiseHeightCm = 3000;
        // Where the two foliage volumes grow (the recipe's Field rect; the whole extent states the whole extent).
        // Required: an empty rect is refused, never read as "everywhere".
        Tools::WorldGen::RectCm FoliageRect;
    };

    struct LandscapeWorldTile
    {
        uint64_t                            Id = 0; // the tile entity's id: names its .dlht
        World::Landscape::LandscapeTileData Data;
    };

    struct LandscapeWorld
    {
        Core::SceneSerialized           Scene;
        std::vector<LandscapeWorldTile> Tiles;
    };

    // @p heightFileKeyPrefix is "assets:<scene dir>/<scene stem>_Landscape/" (the caller derives it from the
    // output path, LandscapeTileBlobPath); a tile's HeightFile is that prefix + "<id>.dlht".
    //
    // WEIGHTS ARE A PURE INTEGER FUNCTION OF THE HEIGHTS: Dirt where rise over run passes 0.35 (full at 0.6),
    // Dry below the map's mid height (full a quarter of NoiseHeightCm lower), Grass the rest, summing to 255.
    // They are written into the BASE EDIT LAYER and merged, as an editor brush writes them: a tile that carries
    // edit layers refuses a direct weight write (LandscapeTileData::RefuseIfMerged).
    Common::ResultStr<LandscapeWorld> BuildLandscapeWorld( const LandscapeWorldSpec&         spec,
                                                           const LandscapeContent&           content,
                                                           const std::string&                heightFileKeyPrefix,
                                                           const Common::Content::AssetGuid& guid,
                                                           WorldStats&                       stats );

    // The GUID a REGENERATION of `outputFile` must keep: parsed from that file's own header when it
    // already exists and the header is well-formed. Absent otherwise (no file yet, or one this build
    // cannot read as a text asset) - the caller mints a fresh AssetGuid in that case, the same rule every
    // other text asset follows (Assets::StampTextHeader). Never derives a GUID from the spec's name: two
    // never-before-written files of one spec must not collide on one identity.
    // ---------------------------------------------------------------------------------------------------
    // THE STRESS WORLD (WP-STRESS-FLY): the landscape world at 64 km, a city of partitioned prefab instances on
    // ground levelled under it, the field's foliage in its rect, and the two scenario fixtures - the flyer
    // (kStressFlyerId: the player's camera, a streaming source and the flight script) and the LWC probe
    // (kStressProbeId: a dynamic box resting on a levelled pad in the far corner). Same purity as above.
    // ---------------------------------------------------------------------------------------------------

    struct StressContent
    {
        LandscapeContent Landscape;   // material, layers and foliage types, resolved from the recipe's keys
        std::string      CityPrefab;  // the prefab's assets: key, as a scene's PrefabPath spells it
        std::string      FlyerScript; // the flight script's assets: key
        MeshRef          ProbeMesh;   // the probe's static mesh, its bounds seat it and size its collider
    };

    // Every number from @p recipe (validated by its reader); @p seed draws the landscape noise, the foliage seeds
    // and each block's quarter turn. The world states its WorldPartition block (the recipe's grid). The city
    // ground and the probe pad are held at the landscape's mid height and blended back over FlattenMarginCm.
    Common::ResultStr<LandscapeWorld> BuildStressWorld( const Tools::WorldGen::StressRecipe& recipe, uint32_t seed,
                                                        const std::string& name, const StressContent& content,
                                                        const std::string&                heightFileKeyPrefix,
                                                        const Common::Content::AssetGuid& guid, WorldStats& stats );

    // The WorldPartition block a generated world states: one LHGrid partition "Main" of @p cellCm cells loaded
    // within @p loadingRangeCm, the instancing HLOD layer, and no root sibling order (an external-entities scene
    // persists none). The grid, corpus, landscape and stress worlds all state it here.
    void StateWorldPartition( Core::SceneSerialized& scene, int64_t cellCm, int64_t loadingRangeCm );

    std::optional<Common::Content::AssetGuid> ExistingWorldGuid( const std::filesystem::path& outputFile );
} // namespace Desert::WorldGen
