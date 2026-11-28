#include <Engine/Audio/ProjectAudioSettingsFile.hpp>

#include <Common/Content/AssetGuid.hpp>
#include <Common/Core/Constants.hpp>

namespace Desert::Audio
{
    Common::ResultStr<ProjectAudioSettings> ReadProjectAudioSettings()
    {
        return ProjectAudioSettings::Read( Common::Constants::Path::PROJECT_CONFIG_PATH /
                                           std::filesystem::path( kAudioSettingsFileName ) );
    }

    Common::ResultStr<SoundClassId> ProjectSoundClass( ProjectClassRole role )
    {
        auto settings = ReadProjectAudioSettings();
        if ( !settings.IsSuccess() )
            return Common::MakeError<SoundClassId>( settings.GetError() );

        const bool         media = role == ProjectClassRole::Media;
        const std::string& text  = media ? settings.GetValue().MediaClass : settings.GetValue().DefaultClass;
        const char*        field = media ? "MediaClass" : "DefaultClass";

        auto guid = Common::Content::AssetGuidFromText( text );
        if ( !guid.IsSuccess() )
            return Common::MakeFormattedError<SoundClassId>( "{} field {}: {}", kAudioSettingsFileName, field,
                                                             guid.GetError() );
        if ( guid.GetValue().IsNull() )
            return Common::MakeFormattedError<SoundClassId>( "{} field {} names no sound class (null GUID)",
                                                             kAudioSettingsFileName, field );
        return Common::MakeSuccess( SoundClassId( guid.GetValue() ) );
    }
} // namespace Desert::Audio
