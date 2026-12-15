#pragma once

#include <Common/Core/ResultStr.hpp>

#include <filesystem>
#include <string>
#include <vector>

// HEADLESS BLENDER, the one way the editor runs it (the .blend mesh converter in BlendImporter.hpp and the scene
// reader in BlendSceneReader.cpp). Blender is started without a shell (Platform/ChildProcess.hpp) as
//   blender --background --factory-startup --disable-autoexec <blend> --python-exit-code 1 --python <script>
//           -- <script arguments>
// --factory-startup keeps the user's preferences and add-ons out of the run, --disable-autoexec keeps the
// file's own Python drivers and scripts from running (a downloaded .blend is untrusted), and --python-exit-code
// turns an exception in the script into a non-zero exit code, so a failed export is never read as a success.
namespace Desert::Editor
{
    /// The Blender executable: the newest "Blender X.Y" (numeric version order) under the Blender Foundation
    /// install folders, then the usual Steam library folders, then /Applications/Blender.app. The error names
    /// every place that was looked at.
    [[nodiscard]] Common::ResultStr<std::filesystem::path> FindBlenderExe();

    /// Runs @p script over @p blend in headless Blender with @p scriptArguments after `--`, Blender's whole output
    /// written to @p outputLog. An error when Blender is not found, cannot be started, or exits with a non-zero
    /// code; the error then holds the exit code and the last lines of the output.
    [[nodiscard]] Common::BoolResultStr RunBlenderScript( const std::filesystem::path&    blend,
                                                          const std::filesystem::path&    script,
                                                          const std::vector<std::string>& scriptArguments,
                                                          const std::filesystem::path&    outputLog );
} // namespace Desert::Editor
