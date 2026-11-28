#pragma once

#include <Engine/Audio/ProjectAudioSettings.hpp>

#include <Audio/AudioMix.hpp>
#include <Common/Core/ResultStr.hpp>

#include <string_view>

namespace Desert::Audio
{
    // The project's audio table lives in one file of the project's Config directory; every reader takes it
    // from here, so the name and the folder are spelled once.
    inline constexpr std::string_view kAudioSettingsFileName = "AudioSettings.json";

    // Reads <project>/Config/AudioSettings.json. Refusals name the file.
    [[nodiscard]] Common::ResultStr<ProjectAudioSettings> ReadProjectAudioSettings();

    // Which of the table's two class fields a caller wants.
    enum class ProjectClassRole
    {
        Default, // a sound named only by path (GameLibrary, timeline audio)
        Media,   // the sound of a video
    };

    // The class GUID the table names for @p role. Refused: an unreadable table, text that is not a GUID and a
    // null GUID, each naming the file and the field. Whether the class exists is the registry's check.
    [[nodiscard]] Common::ResultStr<SoundClassId> ProjectSoundClass( ProjectClassRole role );
} // namespace Desert::Audio
