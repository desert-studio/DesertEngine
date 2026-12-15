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
    // ring the device thread pulls from, sized by the producer, playing in one sound class. PlayedFrames counts
    // what the DEVICE has consumed, so a producer can use it as its master clock; an underrun or a pause is
    // silence, never the end of the stream.
    //
    // THE UNDERRUN COUNT. A device read that is not paused and gets fewer frames than it asked for, before the
    // producer marked the end of its stream, is an audible hole and a stalled clock: it counts one underrun and
    // its missing frames as silent frames. A read after MarkEndOfStream is the stream running out, not a hole.
    // Both counts grow over the voice's life; Flush and Start leave them.
    class StreamingVoice final
    {
    public:
        StreamingVoice();
        ~StreamingVoice();
        StreamingVoice( const StreamingVoice& )            = delete;
        StreamingVoice& operator=( const StreamingVoice& ) = delete;

        // (Re)creates the voice for this format in @p soundClass with a ring of @p ringFrames (the producer's
        // lead plus a device period of room). Empty on success, else why it cannot play. Idempotent for the same
        // format, ring and class while the mix's class set is unchanged.
        std::string            Start( uint32_t sampleRate, uint32_t channels, uint64_t ringFrames,
                                      const SoundClassId& soundClass, ChannelOrder order );
        void                   Push( const float* interleaved, uint64_t frames );
        [[nodiscard]] uint64_t PlayedFrames() const;
        [[nodiscard]] uint64_t QueuedFrames() const;
        void                   SetPaused( bool paused );
        // Drops the queued frames, restarts PlayedFrames at 0 and clears the end-of-stream mark.
        void                   Flush();
        void                   SetVolume( float volume );
        // The producer has pushed its last frame: a short read from here on is the stream's end, not an underrun.
        void                   MarkEndOfStream();
        [[nodiscard]] uint64_t Underruns() const;
        [[nodiscard]] uint64_t SilentFrames() const;

        struct Impl;

    private:
        std::unique_ptr<Impl> m_Impl;
    };
} // namespace Desert::Audio
