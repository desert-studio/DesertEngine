#pragma once

#include <Audio/AudioMix.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace Desert::Audio
{
    // The order of interleaved channels a producer pushes (miniaudio's standard map, or the Vorbis/Opus one).
    enum class ChannelOrder : uint8_t
    {
        Standard,
        Vorbis,
    };

    // A PCM stream a producer pushes into the engine's mix (a movie soundtrack, a voice chat, a synthesizer): a
    // ring of one second the device thread pulls from, playing in one sound class. PlayedFrames counts what
    // the DEVICE has consumed, so a producer can use it as its master clock; an underrun or a pause is silence,
    // never the end of the stream.
    class StreamingVoice final
    {
    public:
        StreamingVoice();
        ~StreamingVoice();
        StreamingVoice( const StreamingVoice& )            = delete;
        StreamingVoice& operator=( const StreamingVoice& ) = delete;

        // (Re)creates the voice for this format in @p soundClass. Empty on success, else why it cannot play.
        // Idempotent for the same format and class while the mix's class set is unchanged.
        std::string            Start( uint32_t sampleRate, uint32_t channels, const SoundClassId& soundClass,
                                      ChannelOrder order );
        void                   Push( const float* interleaved, uint64_t frames );
        [[nodiscard]] uint64_t PlayedFrames() const;
        [[nodiscard]] uint64_t QueuedFrames() const;
        void                   SetPaused( bool paused );
        void                   Flush();
        void                   SetVolume( float volume );

        struct Impl;

    private:
        std::unique_ptr<Impl> m_Impl;
    };
} // namespace Desert::Audio
