#include "StressRecipe.hpp"
#include "RecipeFiles.hpp"

#include <Common/Json/ReadWrite.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <initializer_list>
#include <utility>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace Desert::Tools::WorldGen
{
    // THE FILE'S OWN SHAPE in a named namespace, not an anonymous one: rfl reflects a struct's fields through
    // templates that need the type to have linkage.
    namespace detail
    {
        // THE FILE'S OWN SHAPE. Every key optional: Common::Json::Read fills a missing non-optional field with
        // its default (rfl::DefaultIfMissing), which would turn an absent "TilesPerSide" into 0 or an absent
        // "Prefab" into "" with nothing said - so presence is checked here, by name, after the parse. Unknown keys
        // are refused by the read itself (rfl::NoExtraFields).
        struct LayersFile
        {
            std::optional<std::string> Dirt;
            std::optional<std::string> Grass;
            std::optional<std::string> Dry;
        };

        struct LandscapeFile
        {
            std::optional<std::string> Material;
            std::optional<LayersFile>  Layers;
            std::optional<int32_t>     TilesPerSide;
            std::optional<int32_t>     QuadsPerTile;
            std::optional<int32_t>     SpacingCm;
            std::optional<int32_t>     NoiseHeightCm;
        };

        struct CityFile
        {
            std::optional<std::string>            Prefab;
            std::optional<int64_t>                BlockCm;
            std::optional<std::array<int64_t, 4>> RectCm;
            std::optional<int64_t>                FlattenMarginCm;
        };

        struct FieldFile
        {
            std::optional<std::array<int64_t, 4>>   RectCm;
            std::optional<std::vector<std::string>> Meadow;
            std::optional<std::vector<std::string>> Trees;
        };

        struct FixturesFile
        {
            std::optional<std::string>            FlyerScript;
            std::optional<std::array<int64_t, 3>> FlyerStartCm;
            std::optional<std::string>            ProbeMesh;
            std::optional<std::array<int64_t, 2>> ProbeCm;
        };

        struct PartitionFile
        {
            std::optional<int64_t> CellCm;
            std::optional<int64_t> LoadingRangeCm;
        };

        struct RecipeFile
        {
            std::optional<LandscapeFile> Landscape;
            std::optional<CityFile>      City;
            std::optional<FieldFile>     Field;
            std::optional<FixturesFile>  Fixtures;
            std::optional<PartitionFile> Partition;
        };
    } // namespace detail

    namespace
    {
        // Which sections a recipe file must state; the others it must not.
        enum class RecipeScope
        {
            Stress,    // WorldStress.json: every section
            Landscape, // WorldLandscape.json: Landscape and Field
        };

        // The first key of a stage the file does not state, or null. Staged so a section is known present before
        // its keys are read.
        using Presence = std::pair<bool, const char*>;
        const char* FirstMissing( std::initializer_list<Presence> keys )
        {
            for ( const auto& [present, key] : keys )
                if ( !present )
                    return key;
            return nullptr;
        }

        Common::ResultStr<StressRecipe> Missing( const std::string& file, const char* key )
        {
            return Common::MakeError<StressRecipe>( std::format( "recipe '{}' states no {}", file, key ) );
        }

        RectCm ToRect( const std::array<int64_t, 4>& r )
        {
            return { r[0], r[1], r[2], r[3] };
        }

        // The parse into the contract's struct: every key of every section the scope reads, present.
        Common::ResultStr<StressRecipe> Parse( const detail::RecipeFile& f, const std::string& file, RecipeScope scope )
        {
            if ( const char* key = FirstMissing( { { f.Landscape.has_value(), "Landscape" },
                                                   { f.Field.has_value(), "Field" } } ) )
                return Missing( file, key );
            const detail::LandscapeFile& ls = *f.Landscape;
            const detail::FieldFile&     fd = *f.Field;
            if ( const char* key = FirstMissing(
                      { { ls.Material.has_value(), "Landscape.Material" }, { ls.Layers.has_value(), "Landscape.Layers" },
                        { ls.TilesPerSide.has_value(), "Landscape.TilesPerSide" },
                        { ls.QuadsPerTile.has_value(), "Landscape.QuadsPerTile" },
                        { ls.SpacingCm.has_value(), "Landscape.SpacingCm" },
                        { ls.NoiseHeightCm.has_value(), "Landscape.NoiseHeightCm" },
                        { fd.RectCm.has_value(), "Field.RectCm" }, { fd.Meadow.has_value(), "Field.Meadow" },
                        { fd.Trees.has_value(), "Field.Trees" } } ) )
                return Missing( file, key );
            if ( const char* key = FirstMissing( { { ls.Layers->Dirt.has_value(), "Landscape.Layers.Dirt" },
                                                   { ls.Layers->Grass.has_value(), "Landscape.Layers.Grass" },
                                                   { ls.Layers->Dry.has_value(), "Landscape.Layers.Dry" } } ) )
                return Missing( file, key );

            StressRecipe r;
            r.LandscapeMaterial = *ls.Material;
            r.DirtLayer         = *ls.Layers->Dirt;
            r.GrassLayer        = *ls.Layers->Grass;
            r.DryLayer          = *ls.Layers->Dry;
            r.TilesPerSide      = *ls.TilesPerSide;
            r.QuadsPerTile      = *ls.QuadsPerTile;
            r.SpacingCm         = *ls.SpacingCm;
            r.NoiseHeightCm     = *ls.NoiseHeightCm;
            r.Field             = ToRect( *fd.RectCm );
            r.Meadow            = *fd.Meadow;
            r.Trees             = *fd.Trees;

            if ( scope == RecipeScope::Landscape )
            {
                // A section the landscape presets would not read is a statement nobody honours: refused.
                for ( const auto& [present, key] : { Presence{ f.City.has_value(), "City" },
                                                     Presence{ f.Fixtures.has_value(), "Fixtures" },
                                                     Presence{ f.Partition.has_value(), "Partition" } } )
                    if ( present )
                        return Common::MakeError<StressRecipe>( std::format(
                             "recipe '{}' states a {} section, which the landscape presets do not read", file, key ) );
                // The stress-only fields stay at zero, so nothing downstream can mistake them for stated values.
                r.BlockCm              = 0;
                r.FlattenMarginCm      = 0;
                r.PartitionCellCm      = 0;
                r.PartitionLoadRangeCm = 0;
                return Common::MakeSuccess( std::move( r ) );
            }

            if ( const char* key = FirstMissing( { { f.City.has_value(), "City" },
                                                   { f.Fixtures.has_value(), "Fixtures" },
                                                   { f.Partition.has_value(), "Partition" } } ) )
                return Missing( file, key );
            const detail::CityFile&      city = *f.City;
            const detail::FixturesFile&  fx   = *f.Fixtures;
            const detail::PartitionFile& part = *f.Partition;
            if ( const char* key = FirstMissing(
                      { { city.Prefab.has_value(), "City.Prefab" }, { city.BlockCm.has_value(), "City.BlockCm" },
                        { city.RectCm.has_value(), "City.RectCm" },
                        { city.FlattenMarginCm.has_value(), "City.FlattenMarginCm" },
                        { fx.FlyerScript.has_value(), "Fixtures.FlyerScript" },
                        { fx.FlyerStartCm.has_value(), "Fixtures.FlyerStartCm" },
                        { fx.ProbeMesh.has_value(), "Fixtures.ProbeMesh" }, { fx.ProbeCm.has_value(), "Fixtures.ProbeCm" },
                        { part.CellCm.has_value(), "Partition.CellCm" },
                        { part.LoadingRangeCm.has_value(), "Partition.LoadingRangeCm" } } ) )
                return Missing( file, key );
            r.CityPrefab           = *city.Prefab;
            r.BlockCm              = *city.BlockCm;
            r.City                 = ToRect( *city.RectCm );
            r.FlattenMarginCm      = *city.FlattenMarginCm;
            r.FlyerScript          = *fx.FlyerScript;
            r.FlyerStartCm         = *fx.FlyerStartCm;
            r.ProbeMesh            = *fx.ProbeMesh;
            r.ProbeCm              = *fx.ProbeCm;
            r.PartitionCellCm      = *part.CellCm;
            r.PartitionLoadRangeCm = *part.LoadingRangeCm;
            return Common::MakeSuccess( std::move( r ) );
        }

        // A rect inside [-extent/2, extent/2] on both axes, in doubled centimetres so an odd extent needs no
        // rounding, and not empty.
        Common::BoolResultStr CheckRect( const RectCm& r, int64_t extentCm, const char* name )
        {
            if ( r.MinX >= r.MaxX || r.MinZ >= r.MaxZ )
                return Common::MakeError<bool>( std::format( "{} [{}, {}, {}, {}] is empty or inverted", name,
                                                             r.MinX, r.MinZ, r.MaxX, r.MaxZ ) );
            if ( 2 * r.MinX < -extentCm || 2 * r.MinZ < -extentCm || 2 * r.MaxX > extentCm ||
                 2 * r.MaxZ > extentCm )
                return Common::MakeError<bool>(
                     std::format( "{} [{}, {}, {}, {}] leaves the landscape's {} cm square centred on the origin",
                                  name, r.MinX, r.MinZ, r.MaxX, r.MaxZ, extentCm ) );
            return Common::MakeSuccess( true );
        }

        Common::BoolResultStr CheckPoint( int64_t x, int64_t z, int64_t extentCm, const char* name )
        {
            if ( 2 * std::llabs( x ) > extentCm || 2 * std::llabs( z ) > extentCm )
                return Common::MakeError<bool>(
                     std::format( "{} ({}, {}) lies outside the landscape's {} cm square centred on the origin",
                                  name, x, z, extentCm ) );
            return Common::MakeSuccess( true );
        }

        Common::BoolResultStr CheckKey( const std::string& key, const char* name )
        {
            if ( key.empty() )
                return Common::MakeError<bool>( std::format( "{} is an empty content key", name ) );
            return Common::MakeSuccess( true );
        }

        Common::BoolResultStr ValidateLandscapePart( const StressRecipe& r )
        {
            if ( r.TilesPerSide <= 0 || r.QuadsPerTile <= 0 || r.SpacingCm <= 0 || r.NoiseHeightCm < 0 )
                return Common::MakeError<bool>( std::format( "Landscape TilesPerSide {}, QuadsPerTile {}, "
                                                             "SpacingCm {} must be positive and NoiseHeightCm {} "
                                                             "not negative",
                                                             r.TilesPerSide, r.QuadsPerTile, r.SpacingCm,
                                                             r.NoiseHeightCm ) );
            for ( const auto& [key, name] :
                  { std::pair{ &r.LandscapeMaterial, "Landscape.Material" },
                    std::pair{ &r.DirtLayer, "Layers.Dirt" }, std::pair{ &r.GrassLayer, "Layers.Grass" },
                    std::pair{ &r.DryLayer, "Layers.Dry" } } )
                if ( auto ok = CheckKey( *key, name ); !ok )
                    return ok;
            if ( r.Meadow.empty() || r.Trees.empty() )
                return Common::MakeError<bool>( "Field.Meadow and Field.Trees must each name a foliage type" );
            for ( const auto* list : { &r.Meadow, &r.Trees } )
                for ( const auto& key : *list )
                    if ( auto ok = CheckKey( key, "a Field foliage type" ); !ok )
                        return ok;
            return CheckRect( r.Field, LandscapeExtentCm( r ), "Field.RectCm" );
        }

        Common::ResultStr<StressRecipe> ReadRecipeFile( const std::filesystem::path& path, RecipeScope scope )
        {
            const std::string file = path.generic_string();
            const auto        read = Common::Json::ReadFile<detail::RecipeFile>( path );
            if ( !read )
                return Common::MakeError<StressRecipe>( std::format( "recipe '{}': {}", file, read.GetError() ) );
            auto parsed = Parse( read.GetValue(), file, scope );
            if ( !parsed )
                return parsed;
            const auto valid = scope == RecipeScope::Stress ? ValidateStressRecipe( parsed.GetValue() )
                                                            : ValidateLandscapePart( parsed.GetValue() );
            if ( !valid )
                return Common::MakeError<StressRecipe>( std::format( "recipe '{}': {}", file, valid.GetError() ) );
            return parsed;
        }

        // A disk forecast, stated against what was measured rather than derived from a format nobody pinned:
        // WP_Protocol_Landscape holds 16 tiles of 256 x 256 samples in 9280 KiB on disk (9.06 bytes a sample,
        // the merged heights and weights plus the Base edit layer's), rounded up; an external entity file is
        // one filesystem block (603 WP_Protocol entity files take 2412 KiB).
        constexpr uint64_t kTileBytesPerSample = 10;
        constexpr uint64_t kEntityFileBytes    = 4096;
        // Sun, sky, wind, landscape root, two foliage volumes, flyer, probe - and the scene header file.
        constexpr uint64_t kFixtureFiles = 9;
    } // namespace

    int64_t LandscapeExtentCm( const StressRecipe& recipe )
    {
        return static_cast<int64_t>( recipe.TilesPerSide ) * recipe.QuadsPerTile * recipe.SpacingCm;
    }

    Common::BoolResultStr ValidateStressRecipe( const StressRecipe& r )
    {
        if ( auto ok = ValidateLandscapePart( r ); !ok )
            return ok;
        const int64_t extent = LandscapeExtentCm( r );
        for ( const auto& [key, name] :
              { std::pair{ &r.CityPrefab, "City.Prefab" }, std::pair{ &r.FlyerScript, "Fixtures.FlyerScript" },
                std::pair{ &r.ProbeMesh, "Fixtures.ProbeMesh" } } )
            if ( auto ok = CheckKey( *key, name ); !ok )
                return ok;
        if ( r.BlockCm <= 0 || r.FlattenMarginCm < 0 )
            return Common::MakeError<bool>(
                 std::format( "City.BlockCm {} must be positive and City.FlattenMarginCm {} not negative",
                              r.BlockCm, r.FlattenMarginCm ) );
        if ( auto ok = CheckRect( r.City, extent, "City.RectCm" ); !ok )
            return ok;
        if ( ( r.City.MaxX - r.City.MinX ) % r.BlockCm != 0 || ( r.City.MaxZ - r.City.MinZ ) % r.BlockCm != 0 )
            return Common::MakeError<bool>(
                 std::format( "City.RectCm is {} x {} cm, not a whole number of {} cm blocks",
                              r.City.MaxX - r.City.MinX, r.City.MaxZ - r.City.MinZ, r.BlockCm ) );
        if ( auto ok = CheckPoint( r.FlyerStartCm[0], r.FlyerStartCm[2], extent, "Fixtures.FlyerStartCm" ); !ok )
            return ok;
        if ( auto ok = CheckPoint( r.ProbeCm[0], r.ProbeCm[1], extent, "Fixtures.ProbeCm" ); !ok )
            return ok;
        if ( r.PartitionCellCm <= 0 || r.PartitionLoadRangeCm <= 0 )
            return Common::MakeError<bool>(
                 std::format( "Partition.CellCm {} and Partition.LoadingRangeCm {} must be "
                              "positive",
                              r.PartitionCellCm, r.PartitionLoadRangeCm ) );
        return Common::MakeSuccess( true );
    }

    Common::ResultStr<StressRecipe> ReadStressRecipe( const std::string& projectDir )
    {
        return ReadRecipeFile( std::filesystem::path( projectDir ) / kStressRecipeFileName, RecipeScope::Stress );
    }

    Common::ResultStr<StressRecipe> ReadLandscapeRecipe( const std::string& projectDir )
    {
        return ReadRecipeFile( std::filesystem::path( projectDir ) / kLandscapeRecipeFileName,
                               RecipeScope::Landscape );
    }

    Common::ResultStr<StressRecipe> ShrinkStressRecipe( const StressRecipe& recipe, int32_t tilesPerSide,
                                                        int32_t blocksPerSide )
    {
        StressRecipe r     = recipe;
        r.TilesPerSide     = tilesPerSide;
        const int64_t half = LandscapeExtentCm( r ) / 2;

        // The blocks nearest the world centre along one axis: the run of `blocksPerSide` whose middle is closest
        // to 0, clamped to the recipe's grid.
        const auto nearestRun = [&]( int64_t& lo, int64_t& hi ) -> bool
        {
            const int64_t count = ( hi - lo ) / r.BlockCm;
            if ( blocksPerSide <= 0 || blocksPerSide > count )
                return false;
            // Twice the block index of the origin, less the run's width: the doubled start that centres the run.
            const int64_t doubled = ( -2 * lo ) / r.BlockCm - blocksPerSide;
            const int64_t start   = std::clamp<int64_t>( ( doubled + 1 ) / 2, 0, count - blocksPerSide );
            lo                    = lo + start * r.BlockCm;
            hi                    = lo + blocksPerSide * r.BlockCm;
            return true;
        };
        if ( !nearestRun( r.City.MinX, r.City.MaxX ) || !nearestRun( r.City.MinZ, r.City.MaxZ ) )
            return Common::MakeError<StressRecipe>( std::format(
                 "a {} x {} block city does not fit the recipe's city grid", blocksPerSide, blocksPerSide ) );

        r.Field.MinX = std::max( r.Field.MinX, -half );
        r.Field.MinZ = std::max( r.Field.MinZ, -half );
        r.Field.MaxX = std::min( r.Field.MaxX, half );
        r.Field.MaxZ = std::min( r.Field.MaxZ, half );

        // The probe keeps its pad (and the pad's blend band) on the landscape; the flyer only has to start on it.
        const int64_t probeRoom = std::max<int64_t>( half - 2 * r.FlattenMarginCm, 0 );
        for ( int64_t* v : { &r.ProbeCm[0], &r.ProbeCm[1] } )
            *v = std::clamp( *v, -probeRoom, probeRoom );
        for ( int64_t* v : { &r.FlyerStartCm[0], &r.FlyerStartCm[2] } )
            *v = std::clamp( *v, -half, half );

        if ( auto valid = ValidateStressRecipe( r ); !valid )
            return Common::MakeError<StressRecipe>( "the smoke shrink of the recipe: " + valid.GetError() );
        return Common::MakeSuccess( std::move( r ) );
    }

    uint64_t ProjectedStressBytes( const StressRecipe& recipe )
    {
        const uint64_t tiles =
             static_cast<uint64_t>( recipe.TilesPerSide ) * static_cast<uint64_t>( recipe.TilesPerSide );
        const uint64_t samples =
             static_cast<uint64_t>( recipe.QuadsPerTile + 1 ) * static_cast<uint64_t>( recipe.QuadsPerTile + 1 );
        const uint64_t blocks =
             recipe.BlockCm > 0
                  ? static_cast<uint64_t>( ( recipe.City.MaxX - recipe.City.MinX ) / recipe.BlockCm ) *
                         static_cast<uint64_t>( ( recipe.City.MaxZ - recipe.City.MinZ ) / recipe.BlockCm )
                  : 0;
        // A tile is its height file plus its entity file; a city block is its instance root's entity file (the
        // prefab is expanded by the cook, not here).
        return tiles * ( samples * kTileBytesPerSample + kEntityFileBytes ) +
               ( blocks + kFixtureFiles ) * kEntityFileBytes;
    }
} // namespace Desert::Tools::WorldGen
