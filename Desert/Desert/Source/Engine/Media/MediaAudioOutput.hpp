#pragma once

#include <Audio/StreamingVoice.hpp>
#include <Engine/Media/MediaPlayer.hpp>

namespace Desert::Media
{
    // The MediaPlayer's sound, into the engine's mix through an Audio::StreamingVoice in the project's media
    // sound class. PlayedFrames counts what the DEVICE has consumed — that count is the player's master clock,
    // so an underrun (silence) stalls the picture instead of letting it run away. The ring holds
    // MediaPlayer::kSinkRingSeconds at the stream's rate.
    class MediaAudioOutput final : public IMediaAudioSink
    {
    public:
        MediaAudioOutput()           = default;
        ~MediaAudioOutput() override = default;
        MediaAudioOutput( const MediaAudioOutput& )            = delete;
        MediaAudioOutput& operator=( const MediaAudioOutput& ) = delete;

        std::string            Start( uint32_t sampleRate, uint32_t channels ) override;
        void                   Push( const float* interleaved, uint64_t frames ) override;
        [[nodiscard]] uint64_t PlayedFrames() const override;
        [[nodiscard]] uint64_t QueuedFrames() const override;
        void                   SetPaused( bool paused ) override;
        void                   Flush() override;
        void                   MarkEndOfStream() override;
        [[nodiscard]] uint64_t Underruns() const override;
        [[nodiscard]] uint64_t SilentFrames() const override;

        void SetVolume( float volume );

    private:
        Audio::StreamingVoice m_Voice;
    };
} // namespace Desert::Media
