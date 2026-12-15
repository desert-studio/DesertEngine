#include "StreamingVoice.hpp"

#include <Audio/AudioEngine.hpp>
#include <Audio/AudioMix.hpp>
#include <Common/Content/AssetGuid.hpp>

#include <miniaudio/miniaudio.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <mutex>
#include <vector>

namespace Desert::Audio
{
    struct StreamingVoice::Impl
    {
        ma_data_source_base Base{}; // first member: miniaudio casts the data source back to this struct
        ma_sound            Sound{};
        bool                SoundReady = false;
        float               Volume     = 1.0f; // kept across Start: a volume set before the sound exists holds
        uint32_t            SampleRate = 0;
        uint32_t            Channels   = 0;
        SoundClassId        Class{};
        ChannelOrder        Order      = ChannelOrder::Standard;
        uint64_t            MixVersion = 0; // AudioMix::Version() the sound's class group was taken at

        mutable std::mutex    Lock;
        std::vector<float>    Ring;     // interleaved, capacity = Ring.size() / Channels frames
        uint64_t              Head = 0; // frames ever read (device side), modulo applied on index
        uint64_t              Tail = 0; // frames ever written
        bool                  EndOfStream = false; // under Lock: MarkEndOfStream ran since the last Flush
        std::atomic<uint64_t> Played{ 0 };
        std::atomic<bool>     Paused{ true };
        std::atomic<uint64_t> Underruns{ 0 };
        std::atomic<uint64_t> SilentFrames{ 0 };

        uint64_t CapacityFrames() const
        {
            return Channels != 0 ? Ring.size() / Channels : 0;
        }

        void ReleaseSound()
        {
            if ( !SoundReady )
                return;
            ma_sound_uninit( &Sound );
            ma_data_source_uninit( &Base );
            SoundReady = false;
        }
    };

    namespace
    {
        ma_result OnRead( ma_data_source* source, void* out, ma_uint64 frameCount, ma_uint64* framesRead )
        {
            auto*        impl   = static_cast<StreamingVoice::Impl*>( source );
            auto*        dst    = static_cast<float*>( out );
            const size_t stride = impl->Channels;
            ma_uint64    taken  = 0;
            if ( !impl->Paused.load( std::memory_order_acquire ) )
            {
                const std::lock_guard lock( impl->Lock );
                const uint64_t        capacity = impl->CapacityFrames();
                taken                          = std::min<uint64_t>( frameCount, impl->Tail - impl->Head );
                for ( ma_uint64 i = 0; i < taken; ++i )
                {
                    const size_t from = static_cast<size_t>( ( impl->Head + i ) % capacity ) * stride;
                    std::memcpy( dst + i * stride, impl->Ring.data() + from, stride * sizeof( float ) );
                }
                impl->Head += taken;
                // A short read before the producer's end is a hole the listener hears (a pause asks for nothing).
                if ( taken < frameCount && !impl->EndOfStream )
                {
                    impl->Underruns.fetch_add( 1, std::memory_order_relaxed );
                    impl->SilentFrames.fetch_add( frameCount - taken, std::memory_order_relaxed );
                }
            }
            impl->Played.fetch_add( taken, std::memory_order_release );
            // An underrun (or a pause) is silence, not the end: the sound must keep pulling.
            std::memset( dst + taken * stride, 0,
                         static_cast<size_t>( frameCount - taken ) * stride * sizeof( float ) );
            if ( framesRead != nullptr )
                *framesRead = frameCount;
            return MA_SUCCESS;
        }

        ma_result OnSeek( ma_data_source*, ma_uint64 )
        {
            return MA_NOT_IMPLEMENTED;
        }

        ma_result OnGetDataFormat( ma_data_source* source, ma_format* format, ma_uint32* channels,
                                   ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap )
        {
            auto* impl = static_cast<StreamingVoice::Impl*>( source );
            if ( format != nullptr )
                *format = ma_format_f32;
            if ( channels != nullptr )
                *channels = impl->Channels;
            if ( sampleRate != nullptr )
                *sampleRate = impl->SampleRate;
            if ( channelMap != nullptr )
                ma_channel_map_init_standard( impl->Order == ChannelOrder::Vorbis
                                                   ? ma_standard_channel_map_vorbis
                                                   : ma_standard_channel_map_default,
                                              channelMap, channelMapCap, impl->Channels );
            return MA_SUCCESS;
        }

        ma_result OnGetCursor( ma_data_source*, ma_uint64* cursor )
        {
            *cursor = 0;
            return MA_NOT_IMPLEMENTED;
        }

        ma_result OnGetLength( ma_data_source*, ma_uint64* length )
        {
            *length = 0;
            return MA_NOT_IMPLEMENTED;
        }

        const ma_data_source_vtable kStreamVTable = { OnRead,  OnSeek, OnGetDataFormat, OnGetCursor, OnGetLength,
                                                 nullptr, 0 };
    } // namespace

    StreamingVoice::StreamingVoice() : m_Impl( std::make_unique<Impl>() )
    {
    }

    StreamingVoice::~StreamingVoice()
    {
        m_Impl->ReleaseSound();
    }

    std::string StreamingVoice::Start( uint32_t sampleRate, uint32_t channels, uint64_t ringFrames,
                                       const SoundClassId& soundClass, ChannelOrder order )
    {
        if ( sampleRate == 0 || channels == 0 || ringFrames == 0 )
            return std::format( "a stream of {} Hz, {} channel(s) and a ring of {} frames cannot play", sampleRate,
                                channels, ringFrames );
        // The class group the sound plays in dies with a new class set, so a moved mix version re-creates it.
        if ( m_Impl->SoundReady && sampleRate == m_Impl->SampleRate && channels == m_Impl->Channels &&
             ringFrames == m_Impl->CapacityFrames() && soundClass == m_Impl->Class && order == m_Impl->Order &&
             m_Impl->MixVersion == AudioMix::Get().Version() )
            return {};
        m_Impl->ReleaseSound();

        AudioEngine& audio  = AudioEngine::Get();
        ma_engine*   engine = audio.GetNativeEngine();
        if ( engine == nullptr )
            return "no audio device (the miniaudio engine failed to initialize)";
        ma_sound* group = audio.GetClassGroup( soundClass );
        if ( group == nullptr )
            return std::format( "the sound class {} is not in the mix",
                                Common::Content::AssetGuidToText( soundClass ) );

        m_Impl->SampleRate = sampleRate;
        m_Impl->Channels   = channels;
        m_Impl->Class      = soundClass;
        m_Impl->Order      = order;
        m_Impl->MixVersion = AudioMix::Get().Version();
        m_Impl->Ring.assign( static_cast<size_t>( ringFrames ) * channels, 0.0f );
        Flush();

        ma_data_source_config config = ma_data_source_config_init();
        config.vtable                = &kStreamVTable;
        if ( ma_data_source_init( &config, &m_Impl->Base ) != MA_SUCCESS )
            return "ma_data_source_init failed";
        if ( ma_sound_init_from_data_source( engine, &m_Impl->Base, MA_SOUND_FLAG_NO_SPATIALIZATION, group,
                                             &m_Impl->Sound ) != MA_SUCCESS )
        {
            ma_data_source_uninit( &m_Impl->Base );
            return std::format( "ma_sound_init_from_data_source failed ({} Hz, {} channels)", sampleRate,
                                channels );
        }
        m_Impl->SoundReady = true;
        ma_sound_set_volume( &m_Impl->Sound, m_Impl->Volume );
        ma_sound_start( &m_Impl->Sound );
        return {};
    }

    void StreamingVoice::Push( const float* interleaved, uint64_t frames )
    {
        const std::lock_guard lock( m_Impl->Lock );
        const uint64_t        capacity = m_Impl->CapacityFrames();
        const size_t          stride   = m_Impl->Channels;
        // A producer keeps a bounded lead (well under the ring's second); a push that would overrun the reader
        // drops its oldest unread frames rather than corrupt them.
        if ( m_Impl->Tail + frames - m_Impl->Head > capacity )
            m_Impl->Head = m_Impl->Tail + frames - capacity;
        for ( uint64_t i = 0; i < frames; ++i )
        {
            const size_t to = static_cast<size_t>( ( m_Impl->Tail + i ) % capacity ) * stride;
            std::memcpy( m_Impl->Ring.data() + to, interleaved + i * stride, stride * sizeof( float ) );
        }
        m_Impl->Tail += frames;
    }

    uint64_t StreamingVoice::PlayedFrames() const
    {
        return m_Impl->Played.load( std::memory_order_acquire );
    }

    uint64_t StreamingVoice::QueuedFrames() const
    {
        const std::lock_guard lock( m_Impl->Lock );
        return m_Impl->Tail - m_Impl->Head;
    }

    void StreamingVoice::SetPaused( bool paused )
    {
        m_Impl->Paused.store( paused, std::memory_order_release );
    }

    void StreamingVoice::Flush()
    {
        const std::lock_guard lock( m_Impl->Lock );
        m_Impl->Head = m_Impl->Tail = 0;
        m_Impl->EndOfStream         = false;
        m_Impl->Played.store( 0, std::memory_order_release );
    }

    void StreamingVoice::MarkEndOfStream()
    {
        const std::lock_guard lock( m_Impl->Lock );
        m_Impl->EndOfStream = true;
    }

    uint64_t StreamingVoice::Underruns() const
    {
        return m_Impl->Underruns.load( std::memory_order_relaxed );
    }

    uint64_t StreamingVoice::SilentFrames() const
    {
        return m_Impl->SilentFrames.load( std::memory_order_relaxed );
    }

    void StreamingVoice::SetVolume( float volume )
    {
        m_Impl->Volume = volume;
        if ( m_Impl->SoundReady )
            ma_sound_set_volume( &m_Impl->Sound, volume );
    }
} // namespace Desert::Audio
