#include "MediaAudioOutput.hpp"

#include <Engine/Audio/ProjectAudioSettingsFile.hpp>

#include <cmath>
#include <cstdint>
#include <format>

namespace Desert::Media
{
    std::string MediaAudioOutput::Start( uint32_t sampleRate, uint32_t channels )
    {
        // A movie's soundtrack plays in the class Config/AudioSettings.json names for media, so the player's
        // volume of that class scales it.
        const auto mediaClass = Audio::ProjectSoundClass( Audio::ProjectClassRole::Media );
        if ( !mediaClass.IsSuccess() )
            return mediaClass.GetError();
        // Opus (the only codec of a WebM soundtrack) interleaves in the Vorbis channel order.
        const auto        ringFrames = static_cast<uint64_t>(
             std::ceil( static_cast<double>( sampleRate ) * MediaPlayer::kSinkRingSeconds ) );
        const std::string error      = m_Voice.Start( sampleRate, channels, ringFrames, mediaClass.GetValue(),
                                                      Audio::ChannelOrder::Vorbis );
        if ( error.empty() )
            return {};
        return std::format( "{} (the media class is MediaClass in {})", error, Audio::kAudioSettingsFileName );
    }

    void MediaAudioOutput::Push( const float* interleaved, uint64_t frames )
    {
        m_Voice.Push( interleaved, frames );
    }

    uint64_t MediaAudioOutput::PlayedFrames() const
    {
        return m_Voice.PlayedFrames();
    }

    uint64_t MediaAudioOutput::QueuedFrames() const
    {
        return m_Voice.QueuedFrames();
    }

    void MediaAudioOutput::SetPaused( bool paused )
    {
        m_Voice.SetPaused( paused );
    }

    void MediaAudioOutput::Flush()
    {
        m_Voice.Flush();
    }

    void MediaAudioOutput::MarkEndOfStream()
    {
        m_Voice.MarkEndOfStream();
    }

    uint64_t MediaAudioOutput::Underruns() const
    {
        return m_Voice.Underruns();
    }

    uint64_t MediaAudioOutput::SilentFrames() const
    {
        return m_Voice.SilentFrames();
    }

    void MediaAudioOutput::SetVolume( float volume )
    {
        m_Voice.SetVolume( volume );
    }
} // namespace Desert::Media
