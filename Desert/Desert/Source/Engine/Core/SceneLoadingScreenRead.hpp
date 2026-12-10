#pragma once

// THE LEVEL'S LOADING-SCREEN OVERRIDE, READ ALONE (NAMAQ-PROJECT D10).
//
// A loading screen is shown before the level loads, so it is read before the asset manager can resolve anything:
// only `Settings.LoadingScreen` is read, through the reflected Project::LoadingScreenOverride, and nothing else of
// SceneSettings. Reading the whole SceneSettings there named every asset-handle field (DefaultPawn,
// PlayerController) as "a form this build does not read" - false errors, since the real load
// (SceneSerializer) reads them with a resolver. The boot cover (BootCoverHost) and the Runtime's level screens
// (RuntimeLayer) ask this one function.

#include <Projects/LoadingScreenSettings.hpp>

#include <Common/Json/Document.hpp>

#include <string>
#include <vector>

namespace Desert::Core
{
    /// The override of a scene's "Settings" object @p settings (its LoadingScreen member alone). An absent
    /// LoadingScreen is the default override ("the project's own screen"), not an error. A value that cannot be
    /// read keeps the default and is described in @p errors, one line each, with its path under @p settings;
    /// a build without the reflected type is one line there too.
    [[nodiscard]] Project::LoadingScreenOverride ReadLoadingScreenOverride( const Common::Json::Node& settings,
                                                                            std::vector<std::string>& errors );
} // namespace Desert::Core
