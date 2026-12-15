#pragma once

#include <Engine/Media/MediaCodecs.hpp>
#include <Engine/Media/WebmDemuxer.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Desert::Media
{
    // UE's Media Framework, the same three roles: MediaSource (WHAT to play) → MediaPlayer (the transport:
    // open, play, pause, seek, loop, the clock, OnEndReached) → MediaTexture (WHERE the picture goes, a
    // stable GPU image the UI or a material samples). Sound leaves the player through IMediaAudioSink.

    // A clip: one WebM file (AV1 video and/or Opus audio).
    struct MediaSource
    {
        std::filesystem::path Path;
    };

    // Where decoded sound goes. The sink's PLAYED-frame count is the master clock whenever a sink is
    // attached: the picture follows the sound (frames are skipped or held), never the other way round.
    // THREAD-SAFE: the player's demux thread pushes and reads the counts while the owner's thread reads
    // them too; Start and Flush are only ever called while that thread is stopped. The sink holds at least
    // MediaPlayer::kSinkRingSeconds of sound: the player keeps one second queued ahead of the clock.
    class IMediaAudioSink
    {
    public:
        virtual ~IMediaAudioSink() = default;

        virtual std::string            Start( uint32_t sampleRate, uint32_t channels )   = 0; // empty on success
        virtual void                   Push( const float* interleaved, uint64_t frames ) = 0;
        [[nodiscard]] virtual uint64_t PlayedFrames() const     = 0; // since Start / Flush
        [[nodiscard]] virtual uint64_t QueuedFrames() const     = 0; // pushed, not yet played
        virtual void                   SetPaused( bool paused ) = 0;
        virtual void                   Flush() = 0; // drop queued; PlayedFrames → 0; end unmarked
        // The last frame of the stream is pushed: running dry from here on is the end, not an underrun.
        virtual void MarkEndOfStream() = 0;
        // Reads of the device that got less than they asked for before the end (each an audible hole and a
        // stalled clock), and the frames of silence they played; both grow over the sink's life.
        [[nodiscard]] virtual uint64_t Underruns() const    = 0;
        [[nodiscard]] virtual uint64_t SilentFrames() const = 0;
    };

    enum class MediaPlayerState : uint8_t
    {
        Closed,
        Stopped, // opened, or played to the end without looping, or Stop()ped
        Playing,
        Paused,
        Error,
    };

    class MediaPlayer
    {
    public:
        // Fires each time playback reaches the end of the clip — once per pass: with looping on, once per
        // loop (and playback carries on from the start); with it off, once (and the player stops).
        std::function<void()> OnEndReached;

        // The sound is decoded this far ahead of the clock (ffplay's audio queue): a picture thread that falls
        // behind, or a demux that stalls on the disk, never runs the device dry within it.
        static constexpr double kAudioLeadSeconds = 1.0;
        // The room a sink keeps (IMediaAudioSink): the lead, plus the device periods it pulls while the lead
        // is topped up, plus the last packet pushed on top of a full lead.
        static constexpr double kSinkRingSeconds = 1.5;
        static_assert( kSinkRingSeconds > kAudioLeadSeconds, "the sink's ring holds the player's sound lead" );

        MediaPlayer() = default;
        ~MediaPlayer(); // stops the decode threads
        MediaPlayer( const MediaPlayer& )            = delete;
        MediaPlayer& operator=( const MediaPlayer& ) = delete;

        std::string Open( const MediaSource& source ); // empty on success; Stopped at 0 with the first frame
        void        Close();

        void Play();
        void Pause();
        void Stop(); // Stopped, rewound to the start
        bool Seek( double seconds );
        void SetLooping( bool looping )
        {
            m_Looping = looping;
        }
        bool IsLooping() const
        {
            return m_Looping;
        }

        // Attach before Play. nullptr: the clock is advanced by Tick's delta instead (no sound).
        void SetAudioSink( IMediaAudioSink* sink );

        // Once per frame: advances the clock (when Playing) and selects the frame to show from what the
        // decode threads have ready — it never decodes and, unless SetBlockOnTime, never waits: a frame not
        // decoded yet leaves the current one up (UE's media sample queue). The current frame changes ⇔
        // FrameSerial() changes.
        void Tick( double deltaSeconds );

        // UE's UMediaPlayer::SetBlockOnTime: Tick waits until the frame due at the clock is decoded, so the
        // picture is exact for the time rather than the latest ready (an offline render, a test driving the
        // clock faster than real time). Off by default.
        void SetBlockOnTime( bool block )
        {
            m_BlockOnTime = block;
        }

        MediaPlayerState GetState() const
        {
            return m_State;
        }
        double GetDuration() const
        {
            return static_cast<double>( m_DurationNs ) * 1e-9;
        }
        double GetTime() const
        {
            return static_cast<double>( ClockNs() ) * 1e-9;
        }
        bool HasVideo() const
        {
            return m_Demuxer.Video().Present;
        }
        bool HasAudio() const
        {
            return m_Demuxer.Audio().Present;
        }
        uint32_t GetVideoWidth() const
        {
            return m_Demuxer.Video().Width;
        }
        uint32_t GetVideoHeight() const
        {
            return m_Demuxer.Video().Height;
        }
        uint32_t GetAudioChannels() const
        {
            return m_Audio ? m_Audio->Channels() : 0;
        }
        const VideoFrame* GetCurrentFrame() const
        {
            return m_Current ? &*m_Current : nullptr;
        }
        uint64_t FrameSerial() const
        {
            return m_FrameSerial;
        }
        const std::string& Error() const
        {
            return m_Error;
        }

        // COUNTERS over the player's life, any thread. Decoded: pictures the video decoder produced. Skipped:
        // decoded pictures that left the queue unseen - passed by the clock (the frame skip), or discarded by a
        // rewind, a seek or a close. Every other decoded picture became the current frame (FrameSerial).
        [[nodiscard]] uint64_t DecodedPictures() const
        {
            return m_DecodedPictures.load( std::memory_order_relaxed );
        }
        [[nodiscard]] uint64_t SkippedPictures() const
        {
            return m_SkippedPictures.load( std::memory_order_relaxed );
        }
        // The clock in milliseconds of media time (the owner's thread, as GetTime).
        [[nodiscard]] double PlayedMs() const
        {
            return static_cast<double>( ClockNs() ) * 1e-6;
        }

    private:
        int64_t ClockNs() const;
        void    Rewind( int64_t targetNs );
        void    Present( int64_t clockNs );
        void    Fail( std::string error );

        // TWO DECODE THREADS, A PIPELINE WITH THE SOUND IN FRONT (ffplay's read_thread / audio / video threads
        // and its PacketQueue). "Media Demux" reads the container: a sound packet is decoded and pushed into
        // the sink at once, up to kAudioLeadSeconds ahead of the clock; a picture packet goes to the packet
        // queue. "Media Video" takes a packet, decodes it and queues the picture, at most kMaxQueuedVideo ahead
        // of the clock. A full picture queue stops the video thread only; only the packet queue's byte limit
        // stops the sound (logged once a pass). Both run between StartDecoding and StopDecoding; everything
        // below "demux thread's" and "video thread's" is touched by the owner only while they are stopped
        // (Open, Rewind, Seek, SetAudioSink, Close).
        void StartDecoding();
        void StopDecoding();
        void DemuxLoop();
        bool DemuxOne(); // one packet; false at the end of the container or on a failed sound packet
        void VideoLoop();
        void DropLatePictures( int64_t clockNs ); // under m_Lock: frame skip, counted
        void WaitForFrameAt( int64_t clockNs );

        // demux thread's
        WebmDemuxer                       m_Demuxer;
        std::unique_ptr<OpusAudioDecoder> m_Audio;
        IMediaAudioSink*                  m_Sink     = nullptr;
        int64_t                           m_OriginNs = 0; // media time of the sink's played-frame 0
        std::vector<float>                m_Pcm;          // scratch

        // video thread's
        std::unique_ptr<Av1VideoDecoder> m_Video;
        std::vector<VideoFrame>          m_Decoded; // scratch

        // shared with the decode threads, under m_Lock
        std::mutex              m_Lock;
        std::condition_variable m_Changed;      // a packet or a picture queued or taken, the clock moved, the
                                                // end, an error, a stop
        std::deque<VideoFrame>  m_Queue;        // decoded, not yet shown, in presentation order
        std::deque<MediaPacket> m_VideoPackets; // demuxed picture packets, not yet decoded
        std::size_t             m_VideoPacketBytes = 0;
        bool                    m_PacketLimitLogged = false; // the byte limit held the sound back this pass
        bool                    m_DemuxDone         = false; // the container is read to its end
        bool                    m_VideoDone         = false; // and every picture of it is queued (or no video)
        bool                    m_StopDecoding      = false;
        std::string             m_DecodeError;
        std::atomic<int64_t>    m_DecodeClockNs{ 0 }; // the clock the threads decode toward (no sink)
        std::thread             m_DemuxThread;
        std::thread             m_VideoThread;

        std::atomic<uint64_t> m_DecodedPictures{ 0 };
        std::atomic<uint64_t> m_SkippedPictures{ 0 };

        // the owner's
        MediaPlayerState          m_State       = MediaPlayerState::Closed;
        bool                      m_Looping     = false;
        bool                      m_BlockOnTime = false;
        int64_t                   m_DurationNs  = 0;
        int64_t                   m_InternalNs  = 0; // the clock when there is no sink
        std::optional<VideoFrame> m_Current;
        uint64_t                  m_FrameSerial = 0;
        std::string               m_Error;
    };
} // namespace Desert::Media
