#pragma once

// LOADING-SCREEN contract. Committed before any package starts; edited by none.
//
// THE ONE DESCRIPTION OF A LOADING SCREEN (UE: the Default Loading Screen settings / FLoadingScreenAttributes).
// One type, three users: the project default (Config/Game.json, GameSettings::LoadingScreen, rfl), the per-scene
// override (SceneSettings::LoadingScreen, CoreReflection, .desce) and the editor (Project Settings, World
// Settings, the live preview). The same struct is serialized by both writers with the same wire form: an image is
// {"Guid", "Path"} exactly as every reflected texture slot of a .desce, Path being the `assets:<key>.detex` key.
//
// The Path is what the boot cover reads BEFORE the asset registry exists (Assets::ReadCookedTexture on the
// resolved .detex); the Guid is what the editor and the registry resolve by. Both are written by the picker.

#include <CoreReflection/ReflectionMacros.hpp>

#include <glm/glm.hpp>

#include <string>
#include <vector>

namespace Desert::Project
{
    REFLECT()
    struct LoadingArtRef
    {
        PROPERTY( DisplayName( "Guid" ), ReadOnly )
        std::string Guid; ///< the texture asset's header GUID; empty = no image
        PROPERTY( DisplayName( "Path" ), ReadOnly )
        std::string Path; ///< `assets:<key>.detex`, the key the cover decodes before the registry

        [[nodiscard]] bool IsSet() const { return !Path.empty(); }
        [[nodiscard]] bool operator==( const LoadingArtRef& ) const = default;
    };

    REFLECT()
    enum class LoadingProgressStyle : uint8_t
    {
        Bar,     ///< a thin bar along the bottom band, filled by StartupProgress / the scene load's fraction
        Spinner, ///< eight dots turning in the bottom-right corner; no fraction shown
        None     ///< nothing moves but the tips
    };

    REFLECT()
    enum class LoadingStageVisibility : uint8_t
    {
        Always,  ///< the technical stage line ("Building the renderer 14/25") in every build
        DevOnly, ///< only in Development builds (owner 12-07: the default)
        Never
    };

    REFLECT()
    struct LoadingScreenSettings
    {
        PROPERTY( DisplayName( "Background" ), Category( "Loading Screen" ) )
        LoadingArtRef Background; ///< covers the window (cover fit, centred crop); empty = the accent-free black
        PROPERTY( DisplayName( "Logo" ), Category( "Loading Screen" ) )
        LoadingArtRef Logo; ///< drawn at LoadingScreenLayout's logo rect, aspect kept, alpha blended
        PROPERTY( DisplayName( "Accent" ), Category( "Loading Screen" ), Color )
        glm::vec4 Accent = { 0.93f, 0.71f, 0.38f, 1.0f }; ///< bar / spinner / tip rule colour, linear sRGB
        PROPERTY( DisplayName( "Progress" ), Category( "Loading Screen" ) )
        LoadingProgressStyle Progress = LoadingProgressStyle::Bar;
        PROPERTY( DisplayName( "Show Stage" ), Category( "Loading Screen" ) )
        LoadingStageVisibility ShowStage = LoadingStageVisibility::DevOnly;
        PROPERTY( DisplayName( "Tips" ), Category( "Loading Screen" ) )
        std::vector<std::string> Tips; ///< one shown at a time, in order, starting at a per-launch index
        PROPERTY( DisplayName( "Tip Seconds" ), Category( "Loading Screen" ), Range( 2.0f, 30.0f ) )
        float TipSeconds = 6.0f;
        PROPERTY( DisplayName( "Fade Out" ), Category( "Loading Screen" ), Range( 0.0f, 3.0f ) )
        float FadeOut = 0.4f; ///< seconds the screen fades into the first game frame (was SceneSettings::SplashFade)
        PROPERTY( DisplayName( "Minimum Seconds" ), Category( "Loading Screen" ), Range( 0.0f, 10.0f ) )
        float MinimumSeconds = 0.0f; ///< the screen stays at least this long (was SceneSettings::SplashDuration)

        [[nodiscard]] bool operator==( const LoadingScreenSettings& ) const = default;
    };

    /// The per-scene override (SceneSettings::LoadingScreen): Override=false means "the project default".
    REFLECT()
    struct LoadingScreenOverride
    {
        PROPERTY( DisplayName( "Override Project Default" ), Category( "Loading Screen" ) )
        bool Override = false;
        PROPERTY( DisplayName( "Screen" ), Category( "Loading Screen" ) )
        LoadingScreenSettings Screen;

        [[nodiscard]] bool operator==( const LoadingScreenOverride& ) const = default;
    };

    /// The screen shown while loading a scene whose override is @p scene: the override if set, else @p project.
    /// The ONE resolution rule; the boot, a travel and the editor preview all call it.
    [[nodiscard]] inline const LoadingScreenSettings& ResolveLoadingScreen( const LoadingScreenOverride& scene,
                                                                           const LoadingScreenSettings& project )
    {
        return scene.Override ? scene.Screen : project;
    }
} // namespace Desert::Project
