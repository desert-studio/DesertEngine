#pragma once

#include <Common/Core/ResultStr.hpp>

#include <filesystem>
#include <map>
#include <string>

namespace Desert::Audio
{
    /// The project's audio table, `Config/AudioSettings.json` (same kind as CollisionProfiles.json): which sound
    /// class asset a sound named only by path plays in, which one a video's sound plays in, and what each SNDW v1
    /// / settings v1 class name became. One source of the class GUIDs for the migrator and the runtime; read
    /// without the content registry. GUIDs are their text form (`Common::Content::AssetGuidFromText`).
    struct ProjectAudioSettings
    {
        std::string                        DefaultClass;
        std::string                        MediaClass;
        std::map<std::string, std::string> LegacyClassNames;

        /// Reads @p path; refuses a missing file and a document of another shape, naming the file.
        [[nodiscard]] static Common::ResultStr<ProjectAudioSettings> Read( const std::filesystem::path& path );
    };
} // namespace Desert::Audio
