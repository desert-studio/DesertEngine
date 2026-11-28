#include <Engine/Audio/ProjectAudioSettings.hpp>

#include <Common/Json/ReadWrite.hpp>
#include <Common/Utilities/FileSystem.hpp>

namespace Desert::Audio
{
    Common::ResultStr<ProjectAudioSettings> ProjectAudioSettings::Read( const std::filesystem::path& path )
    {
        // Through the VFS as well as the disk: a packaged game reads the table out of its archive.
        if ( !Common::Utils::FileSystem::Exists( path ) )
            return Common::MakeFormattedError<ProjectAudioSettings>( "audio settings '{}' do not exist",
                                                                     path.string() );
        // A refusal of the read names the file already.
        return Common::Json::ReadFile<ProjectAudioSettings>( path );
    }
} // namespace Desert::Audio
