#pragma once

#include <Engine/Core/SceneUpgrade/SceneUpgradeSteps.hpp>

#include <rflcpp/rfl/Generic.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// One step of the scene upgrade (SceneUpgradeSteps.cpp holds the table that orders it).
namespace Desert::Core
{
    //  81 - ONE LOADING SCREEN PER SCENE (LOADING-SCREEN, D10). SceneSettings SplashSprite / SplashDuration /
    //       SplashFade served two mechanisms at once - the Runtime's post-load splash animation and the image its
    //       loading screen drew - and are gone with the animation. The scene states its loading screen as
    //       SceneSettings::LoadingScreen (Project::LoadingScreenOverride): Override false = the project's own
    //       (Config/Game.json, GameSettings::LoadingScreen). A stated sprite becomes the override's Background
    //       ({Guid, Path} as written), the duration its MinimumSeconds and the fade its FadeOut, with Override
    //       true; an unset sprite showed nothing, so its duration and fade are dropped with it
    //       (MigrateLoadingScreenV80ToV81).
    //
    //       THE STEP IS THE SETTINGS BLOCK'S; THE RECORDS ARE UNTOUCHED. The table's Run states that for every
    //       scene and prefab (a prefab has no settings), and Tools/SceneMigrator runs the block part on the files
    //       (scene-only, like the settings steps below the floor). A file the migrator has not raised keeps the
    //       three keys as undeclared ones when the engine loads it (named once in the load's warning) and shows
    //       the project's screen.
    inline constexpr int kSceneVersionLoadingScreen = 81;

    // What MigrateLoadingScreenV80ToV81 did to one settings block.
    struct LoadingScreenReport
    {
        std::size_t              Dropped    = 0;     // SplashSprite / SplashDuration / SplashFade keys removed
        bool                     Overridden = false; // a stated sprite became LoadingScreen {Override true, ...}
        std::vector<std::string> Refused;            // non-empty: the block is left as it was
    };

    // PURE (no filesystem, no globals): edits the scene's settings block in place. Refuses - and leaves the block
    // untouched - a stated sprite that is not {Guid, Path}, or one that would overwrite a LoadingScreen the block
    // already states; @p name names the file in the refusal.
    LoadingScreenReport MigrateLoadingScreenV80ToV81( std::optional<rfl::Generic>& settings,
                                                      std::string_view             name );

    // The table row's adapter: the records of a scene or a prefab hold nothing this step changes.
    [[nodiscard]] StepOutcome RunLoadingScreen( UpgradeContext& context );
} // namespace Desert::Core
