#include "MediaPlayer.hpp"

#include <Common/Core/EngineThread.hpp>
#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <string>

namespace Desert::Media
{
    namespace
    {
        constexpr uint64_t kAudioLeadFrames =
             static_cast<uint64_t>( OpusAudioDecoder::kSampleRate * MediaPlayer::kAudioLeadSeconds );
        // Reading on for the picture packets also pushes the sound interleaved with them: above this the demux
        // reads no further, so a sink's ring (kSinkRingSeconds) never overruns by one Opus packet (120 ms at
        // most).
        constexpr uint64_t kAudioCeilingFrames =
             static_cast<uint64_t>( OpusAudioDecoder::kSampleRate * ( MediaPlayer::kSinkRingSeconds - 0.12 ) );
        static_assert( kAudioCeilingFrames > kAudioLeadFrames, "the sound lead fits under the ring's ceiling" );
        constexpr size_t kMaxQueuedVideo        = 8;  // decoded pictures ahead of the clock, at most
        constexpr size_t kMaxQueuedVideoPackets = 32; // demuxed picture packets the demux reads ahead for the
                                                      // picture thread when the sound has its lead
        // The demux reads past kMaxQueuedVideoPackets while the sound is short of its lead (the container
        // interleaves them); this bounds the packets it holds for a picture thread that is behind. A 4K AV1
        // packet is tens to hundreds of KB, so the limit is seconds of picture.
        constexpr size_t kMaxQueuedVideoPacketBytes = std::size_t{ 32 } << 20;
        // The sound drains on the device's thread without telling anyone: a demux waiting for room in the lead
        // looks again this often (well under the lead).
        constexpr auto kSoundPollPeriod = std::chrono::milliseconds( 4 );
    } // namespace

    MediaPlayer::~MediaPlayer()
    {
        StopDecoding();
    }

    std::string MediaPlayer::Open( const MediaSource& source )
    {
        Close();
        if ( std::string error = m_Demuxer.Open( source.Path ); !error.empty() )
        {
            Fail( error );
            return error;
        }
        m_DurationNs = m_Demuxer.DurationNs();
        if ( m_DurationNs <= 0 )
        {
            Fail( std::format( "{}: the Segment Info carries no Duration", source.Path.string() ) );
            return m_Error;
        }
        if ( m_Demuxer.Video().Present )
        {
            m_Video = std::make_unique<Av1VideoDecoder>();
            if ( std::string error = m_Video->Open(); !error.empty() )
            {
                Fail( std::format( "{}: {}", source.Path.string(), error ) );
                return m_Error;
            }
        }
        if ( m_Demuxer.Audio().Present )
        {
            m_Audio = std::make_unique<OpusAudioDecoder>();
            if ( std::string error = m_Audio->Open( m_Demuxer.Audio() ); !error.empty() )
            {
                Fail( std::format( "{}: {}", source.Path.string(), error ) );
                return m_Error;
            }
        }
        m_State = MediaPlayerState::Stopped;
        if ( m_Sink != nullptr && m_Audio )
            if ( std::string error = m_Sink->Start( OpusAudioDecoder::kSampleRate, m_Audio->Channels() );
                 !error.empty() )
            {
                Fail( std::format( "{}: audio output: {}", source.Path.string(), error ) );
                return m_Error;
            }
        Rewind( 0 );
        // The first frame is there to show before Play: an open is a preroll (UE's media "prepared"), so it
        // waits for that one picture; the frames after it never are.
        WaitForFrameAt( 0 );
        Tick( 0.0 );
        return m_State == MediaPlayerState::Error ? m_Error : std::string{};
    }

    void MediaPlayer::Close()
    {
        StopDecoding();
        if ( m_Sink != nullptr )
        {
            m_Sink->Flush();
            m_Sink->SetPaused( true ); // nothing plays: a device read now is not a hole in a stream
        }
        m_Demuxer = WebmDemuxer{};
        m_Video.reset();
        m_Audio.reset();
        m_SkippedPictures.fetch_add( m_Queue.size(), std::memory_order_relaxed );
        m_Queue.clear();
        m_VideoPackets.clear();
        m_VideoPacketBytes = 0;
        m_Current.reset();
        m_State      = MediaPlayerState::Closed;
        m_DurationNs = 0;
        m_DemuxDone  = false;
        m_VideoDone  = false;
        m_DecodeError.clear();
        m_Error.clear();
    }

    void MediaPlayer::SetAudioSink( IMediaAudioSink* sink )
    {
        const bool open = m_State != MediaPlayerState::Closed && m_State != MediaPlayerState::Error;
        if ( open )
            StopDecoding(); // the demux thread pushes into the sink being replaced
        const int64_t clock = open ? ClockNs() : 0;
        m_Sink              = sink;
        if ( !open )
            return;
        if ( m_Sink != nullptr && m_Audio )
            if ( std::string error = m_Sink->Start( OpusAudioDecoder::kSampleRate, m_Audio->Channels() );
                 !error.empty() )
            {
                Fail( std::format( "audio output: {}", error ) );
                return;
            }
        Rewind( clock );
    }

    void MediaPlayer::Play()
    {
        if ( m_State != MediaPlayerState::Stopped && m_State != MediaPlayerState::Paused )
            return;
        m_State = MediaPlayerState::Playing;
        if ( m_Sink != nullptr )
            m_Sink->SetPaused( false );
    }

    void MediaPlayer::Pause()
    {
        if ( m_State != MediaPlayerState::Playing )
            return;
        m_State = MediaPlayerState::Paused;
        if ( m_Sink != nullptr )
            m_Sink->SetPaused( true );
    }

    void MediaPlayer::Stop()
    {
        if ( m_State == MediaPlayerState::Closed || m_State == MediaPlayerState::Error )
            return;
        m_State = MediaPlayerState::Stopped;
        Rewind( 0 );
        WaitForFrameAt( 0 );
        Tick( 0.0 );
    }

    bool MediaPlayer::Seek( double seconds )
    {
        if ( m_State == MediaPlayerState::Closed || m_State == MediaPlayerState::Error )
            return false;
        const int64_t target =
             std::clamp<int64_t>( static_cast<int64_t>( std::llround( seconds * 1e9 ) ), 0, m_DurationNs );
        StopDecoding();
        if ( !m_Demuxer.Seek( target ) )
        {
            m_Error = m_Demuxer.Error();
            StartDecoding(); // the position is unchanged; decoding carries on from it
            return false;
        }
        Rewind( target );
        // A seek lands on the frame at the target before it returns (as Open shows the first one).
        WaitForFrameAt( target );
        Tick( 0.0 );
        return true;
    }

    int64_t MediaPlayer::ClockNs() const
    {
        if ( m_Sink != nullptr && m_Audio )
            return m_OriginNs +
                   static_cast<int64_t>( m_Sink->PlayedFrames() * 1000000000ull / OpusAudioDecoder::kSampleRate );
        return m_InternalNs;
    }

    void MediaPlayer::Rewind( int64_t targetNs )
    {
        StopDecoding();
        m_Demuxer.Seek( targetNs ); // to 0 always succeeds; a non-zero target was checked by Seek()
        if ( m_Video )
            m_Video->Flush();
        if ( m_Audio )
            m_Audio->Reset( targetNs ); // drops the SeekPreRoll lead the demuxer restarted early by
        if ( m_Sink != nullptr )
        {
            m_Sink->Flush();
            // A clip without sound has none to run out of: its stream is over from the start.
            if ( !m_Audio )
                m_Sink->MarkEndOfStream();
            m_Sink->SetPaused( m_State != MediaPlayerState::Playing );
        }
        m_SkippedPictures.fetch_add( m_Queue.size(), std::memory_order_relaxed );
        m_Queue.clear();
        m_VideoPackets.clear();
        m_VideoPacketBytes  = 0;
        m_PacketLimitLogged = false;
        m_OriginNs          = targetNs;
        m_InternalNs        = targetNs;
        m_DemuxDone         = false;
        m_VideoDone         = !m_Video;
        m_DecodeError.clear();
        m_DecodeClockNs.store( targetNs );
        StartDecoding();
    }

    void MediaPlayer::Fail( std::string error )
    {
        m_Error = std::move( error );
        m_State = MediaPlayerState::Error;
        if ( m_Sink != nullptr )
            m_Sink->SetPaused( true ); // the stream stopped feeding it: its silence is not an underrun
    }

    void MediaPlayer::StartDecoding()
    {
        if ( m_DemuxThread.joinable() || m_State == MediaPlayerState::Closed ||
             m_State == MediaPlayerState::Error )
            return;
        m_StopDecoding = false;
        m_DemuxThread  = Common::StartEngineThread( "Media Demux", Common::ThreadPriority::Normal,
                                                    [this]() noexcept { DemuxLoop(); } );
        if ( m_Video )
            m_VideoThread = Common::StartEngineThread( "Media Video", Common::ThreadPriority::Normal,
                                                       [this]() noexcept { VideoLoop(); } );
    }

    void MediaPlayer::StopDecoding()
    {
        if ( !m_DemuxThread.joinable() && !m_VideoThread.joinable() )
            return;
        {
            const std::lock_guard lock( m_Lock );
            m_StopDecoding = true;
        }
        m_Changed.notify_all();
        if ( m_DemuxThread.joinable() )
            m_DemuxThread.join();
        if ( m_VideoThread.joinable() )
            m_VideoThread.join();
    }

    void MediaPlayer::DemuxLoop()
    {
        // Sound is decoded ahead in every state: a paused sink buffers it, so Play starts with it queued.
        const bool wantSound = m_Sink != nullptr && m_Audio;
        // Neither track is consumed (a sound-only clip without a sink): the container is read through to its
        // end, which is what ends the clip.
        const bool readThrough = !wantSound && !m_Video;
        for ( ;; )
        {
            {
                std::unique_lock lock( m_Lock );
                for ( ;; )
                {
                    if ( m_StopDecoding || m_DemuxDone || !m_DecodeError.empty() )
                        return;
                    const uint64_t queued       = wantSound ? m_Sink->QueuedFrames() : 0;
                    const bool     soundShort   = wantSound && queued < kAudioLeadFrames;
                    const bool     soundFull    = wantSound && queued >= kAudioCeilingFrames;
                    const bool     packetsShort = m_Video && m_VideoPackets.size() < kMaxQueuedVideoPackets;
                    const bool     bytesFull    = m_VideoPacketBytes >= kMaxQueuedVideoPacketBytes;
                    if ( !bytesFull && !soundFull && ( soundShort || packetsShort || readThrough ) )
                        break;
                    if ( bytesFull && soundShort && !m_PacketLimitLogged )
                    {
                        // The one thing allowed to hold the sound back: a picture thread so far behind that its
                        // packets fill the byte limit. The device runs dry from here (counted as underruns).
                        m_PacketLimitLogged       = true;
                        const std::size_t packets = m_VideoPackets.size();
                        lock.unlock();
                        LOG_WARN(
                             "[Media] the picture decoder is {} packet(s) ({} MB) behind the sound: the sound "
                             "waits for it and the device will run dry",
                             packets, kMaxQueuedVideoPacketBytes >> 20 );
                        lock.lock();
                        continue;
                    }
                    // Wakes: the video thread took a packet, a stop; the sound drains unannounced, so with a sink
                    // the wait is bounded.
                    if ( wantSound )
                        m_Changed.wait_for( lock, kSoundPollPeriod );
                    else
                        m_Changed.wait( lock );
                }
            }
            if ( !DemuxOne() )
            {
                m_Changed.notify_all();
                return;
            }
        }
    }

    bool MediaPlayer::DemuxOne()
    {
        MediaPacket packet;
        if ( !m_Demuxer.NextPacket( packet ) )
        {
            std::string error = m_Demuxer.Error();
            if ( error.empty() && m_Sink != nullptr && m_Audio )
                m_Sink->MarkEndOfStream();
            const std::lock_guard lock( m_Lock );
            if ( m_DecodeError.empty() )
                m_DecodeError = std::move( error );
            m_DemuxDone = true;
            return false;
        }

        if ( packet.Kind == MediaTrackKind::Video && m_Video )
        {
            {
                const std::lock_guard lock( m_Lock );
                m_VideoPacketBytes += packet.Data.size();
                m_VideoPackets.push_back( std::move( packet ) );
            }
            m_Changed.notify_all();
        }
        else if ( packet.Kind == MediaTrackKind::Audio && m_Audio && m_Sink != nullptr )
        {
            m_Pcm.clear();
            const int64_t frames = m_Audio->Decode( packet, m_Pcm );
            if ( frames < 0 )
            {
                const std::lock_guard lock( m_Lock );
                if ( m_DecodeError.empty() )
                    m_DecodeError = m_Audio->Error();
                return false;
            }
            // The decoder has already dropped the sound before the restart target (Reset), so played-frame 0
            // is exactly the target time.
            if ( frames > 0 )
                m_Sink->Push( m_Pcm.data(), static_cast<uint64_t>( frames ) );
        }
        return true;
    }

    void MediaPlayer::VideoLoop()
    {
        const bool wantSound = m_Sink != nullptr && m_Audio;
        for ( ;; )
        {
            MediaPacket packet;
            bool        drain = false;
            {
                // The clock is read under the lock the owner publishes it under: a clock moved between the read
                // and the wait below would otherwise be a lost wake-up (Tick notifies after every move).
                std::unique_lock lock( m_Lock );
                for ( ;; )
                {
                    if ( m_StopDecoding || !m_DecodeError.empty() )
                        return;
                    // Pictures the clock has already passed are dropped as they arrive (the skip Present does),
                    // so a decoder behind the clock catches up instead of filling the queue with the past.
                    DropLatePictures( wantSound ? ClockNs() : m_DecodeClockNs.load() );
                    if ( m_Queue.size() < kMaxQueuedVideo )
                    {
                        if ( !m_VideoPackets.empty() )
                            break;
                        if ( m_DemuxDone )
                        {
                            drain = true;
                            break;
                        }
                    }
                    m_Changed.wait( lock ); // a packet, room in the queue, the clock, the end, a stop
                }
                if ( !drain )
                {
                    packet = std::move( m_VideoPackets.front() );
                    m_VideoPackets.pop_front();
                    m_VideoPacketBytes -= packet.Data.size();
                }
            }
            if ( !drain )
                m_Changed.notify_all(); // room in the packet queue for the demux

            m_Decoded.clear();
            if ( drain )
            {
                m_Video->Drain( m_Decoded );
                {
                    const std::lock_guard lock( m_Lock );
                    for ( VideoFrame& f : m_Decoded )
                        m_Queue.push_back( std::move( f ) );
                    m_DecodedPictures.fetch_add( m_Decoded.size(), std::memory_order_relaxed );
                    m_VideoDone = true;
                }
                m_Changed.notify_all();
                return;
            }
            if ( !m_Video->Decode( packet, m_Decoded ) )
            {
                {
                    const std::lock_guard lock( m_Lock );
                    if ( m_DecodeError.empty() )
                        m_DecodeError = m_Video->Error();
                }
                m_Changed.notify_all();
                return;
            }
            if ( !m_Decoded.empty() )
            {
                {
                    const std::lock_guard lock( m_Lock );
                    for ( VideoFrame& f : m_Decoded )
                        m_Queue.push_back( std::move( f ) );
                    m_DecodedPictures.fetch_add( m_Decoded.size(), std::memory_order_relaxed );
                }
                m_Changed.notify_all();
            }
        }
    }

    void MediaPlayer::DropLatePictures( int64_t clockNs )
    {
        while ( m_Queue.size() >= 2 && m_Queue[1].PtsNs <= clockNs )
        {
            m_Queue.pop_front();
            m_SkippedPictures.fetch_add( 1, std::memory_order_relaxed );
        }
    }

    void MediaPlayer::WaitForFrameAt( int64_t clockNs )
    {
        // Until the queue holds a frame AFTER the clock (so the one due is known), or there will be no more.
        std::unique_lock lock( m_Lock );
        m_Changed.wait( lock,
                        [&]
                        {
                            return !m_Video || m_VideoDone || !m_DecodeError.empty() ||
                                   !m_VideoThread.joinable() ||
                                   ( !m_Queue.empty() && m_Queue.back().PtsNs > clockNs ) ||
                                   m_Queue.size() >= kMaxQueuedVideo;
                        } );
    }

    void MediaPlayer::Present( int64_t clockNs )
    {
        // Frame SKIP: every queued frame whose successor is also due is dropped unseen. Frame REPEAT: when
        // the next frame is not due yet the current one simply stays.
        bool taken = false;
        {
            const std::lock_guard lock( m_Lock );
            DropLatePictures( clockNs );
            if ( !m_Queue.empty() && ( m_Queue.front().PtsNs <= clockNs || !m_Current ) )
            {
                m_Current = std::move( m_Queue.front() );
                m_Queue.pop_front();
                taken = true;
            }
        }
        if ( taken )
        {
            ++m_FrameSerial;
            m_Changed.notify_all(); // room in the queue
        }
    }

    void MediaPlayer::Tick( double deltaSeconds )
    {
        if ( m_State == MediaPlayerState::Closed || m_State == MediaPlayerState::Error )
            return;
        if ( m_State == MediaPlayerState::Playing && ( m_Sink == nullptr || !m_Audio ) )
            m_InternalNs += static_cast<int64_t>( std::llround( deltaSeconds * 1e9 ) );

        const int64_t clock = ClockNs();
        {
            const std::lock_guard lock( m_Lock );
            m_DecodeClockNs.store( clock );
        }
        m_Changed.notify_all();
        if ( m_BlockOnTime )
            WaitForFrameAt( clock );

        std::string decodeError;
        {
            const std::lock_guard lock( m_Lock );
            decodeError = m_DecodeError;
        }
        if ( !decodeError.empty() )
        {
            StopDecoding();
            Fail( std::move( decodeError ) );
            return;
        }
        Present( clock );

        bool drained = false;
        {
            const std::lock_guard lock( m_Lock );
            drained = m_DemuxDone && m_VideoDone && m_Queue.empty();
        }
        if ( m_State != MediaPlayerState::Playing || !drained )
            return;
        // The end: every frame shown and, with a sink, every sample played; without one, the clock has
        // passed the container's duration.
        const bool soundDone =
             ( m_Sink != nullptr && m_Audio ) ? m_Sink->QueuedFrames() == 0 : clock >= m_DurationNs;
        if ( !soundDone )
            return;
        if ( m_Looping )
        {
            Rewind( 0 );
            if ( OnEndReached )
                OnEndReached();
            if ( m_BlockOnTime )
                WaitForFrameAt( 0 );
            Present( 0 );
            return;
        }
        // Stopped and rewound, as Stop() leaves it: the next Play() plays the clip again from the start.
        m_State = MediaPlayerState::Stopped;
        Rewind( 0 );
        if ( OnEndReached )
            OnEndReached();
    }
} // namespace Desert::Media
