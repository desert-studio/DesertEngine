#pragma once

#if DESERT_DEV_INSTRUMENTS

#include "RuntimeShot.hpp"

#include <Common/Core/ResultStr.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace Desert::Player
{
    /**
     * THE MEASURED TRAVEL (`--travel <scene> --travel-shot <png>`, development instruments only, like --shot).
     *
     * After the game shot of the first level is written, the game travels to @c Scene through the world's own
     * travel (LevelTravel::Open, the call a UI button or a script makes), photographs the FIRST loading screen
     * of that travel as the `_loading` sibling of @c Shot, the travelled level's first game frame as @c Shot,
     * rewrites the boot report with the travel timers (BootReport.hpp) and only then ends the run.
     */
    struct RuntimeTravelRequest
    {
        std::string Scene; ///< the level travelled to, as LevelTravel::Open takes it; empty = no travel
        std::string Shot;  ///< the travelled level's first game frame (PNG)

        [[nodiscard]] bool Active() const
        {
            return !Scene.empty();
        }
        /// `<stem>_loading<ext>` beside @c Shot: the travel's first loading screen.
        [[nodiscard]] std::string LoadingShot() const
        {
            const std::filesystem::path shot( Shot );
            return ( shot.parent_path() / ( shot.stem().string() + "_loading" + shot.extension().string() ) )
                 .string();
        }
    };

    /**
     * @brief Pure parse of the travel flags out of @p args (argv[1..]); unknown tokens are other parsers'.
     *
     * Refused, never ignored: a flag without its value, a travel without its shot (nothing would end the run on
     * the travelled level) or a travel without the game shot it follows (`--shot`, @p shot).
     */
    [[nodiscard]] inline Common::ResultStr<RuntimeTravelRequest>
    ParseRuntimeTravel( const std::vector<std::string>& args, const RuntimeShot& shot )
    {
        RuntimeTravelRequest out;
        for ( size_t i = 0; i < args.size(); ++i )
        {
            if ( args[i] == "--travel" )
            {
                if ( i + 1 >= args.size() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<RuntimeTravelRequest>(
                         "--travel needs a scene, e.g. --travel Content/Scenes/FIELD_Barn.desce" );
                out.Scene = args[++i];
            }
            else if ( args[i] == "--travel-shot" )
            {
                if ( i + 1 >= args.size() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<RuntimeTravelRequest>(
                         "--travel-shot needs an output path, e.g. --travel-shot travel.png" );
                out.Shot = args[++i];
            }
        }
        if ( out.Scene.empty() != out.Shot.empty() )
            return Common::MakeError<RuntimeTravelRequest>(
                 "--travel and --travel-shot come together: the travelled frame is what ends the run" );
        if ( out.Active() && !shot.Active() )
            return Common::MakeError<RuntimeTravelRequest>(
                 "--travel follows the game shot: pass --shot <png> as well" );
        return Common::MakeSuccess( std::move( out ) );
    }
} // namespace Desert::Player

#endif // DESERT_DEV_INSTRUMENTS
