#include <Editor/Import/ExrSource.hpp>

#include <Common/Core/Math/Rounding.hpp>
#include <Engine/Graphic/PixelPack.hpp>

#include <openexr.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>

namespace Desert::Editor
{
    namespace
    {
        /// The source bytes OpenEXRCore reads through its stream callbacks, and the first error it reported.
        struct ExrMemoryStream
        {
            std::string_view Bytes;
            std::string      FirstError;
        };

        int64_t ExrReadMemory( exr_const_context_t, void* userdata, void* buffer, uint64_t size, uint64_t offset,
                               exr_stream_error_func_ptr_t )
        {
            const std::string_view bytes = static_cast<ExrMemoryStream*>( userdata )->Bytes;
            if ( offset >= bytes.size() )
                return 0;
            const uint64_t n = std::min<uint64_t>( size, bytes.size() - offset );
            std::memcpy( buffer, bytes.data() + offset, n );
            return static_cast<int64_t>( n );
        }

        int64_t ExrSizeMemory( exr_const_context_t, void* userdata )
        {
            return static_cast<int64_t>( static_cast<ExrMemoryStream*>( userdata )->Bytes.size() );
        }

        void ExrRecordError( exr_const_context_t ctxt, exr_result_t code, const char* message )
        {
            void* userdata = nullptr;
            if ( exr_get_user_data( ctxt, &userdata ) != EXR_ERR_SUCCESS || userdata == nullptr )
                return;
            auto& stream = *static_cast<ExrMemoryStream*>( userdata );
            if ( stream.FirstError.empty() )
                stream.FirstError =
                     std::format( "{}: {}", exr_get_error_code_as_string( code ),
                                  message != nullptr ? message : exr_get_default_error_message( code ) );
        }

        /// Which RGBA slot a channel feeds: the name after the last '.', so a layered `diffuse.R` is R.
        /// `Y` (luminance-only files) feeds R, G and B; anything else is not read. -1 = not read, 4 = Y.
        int ExrChannelSlot( std::string_view name )
        {
            if ( const size_t dot = name.rfind( '.' ); dot != std::string_view::npos )
                name = name.substr( dot + 1 );
            if ( name == "R" )
                return 0;
            if ( name == "G" )
                return 1;
            if ( name == "B" )
                return 2;
            if ( name == "A" )
                return 3;
            if ( name == "Y" )
                return 4;
            return -1;
        }
    } // namespace

    bool IsExrSource( const std::string_view bytes, const std::string_view sourceKey )
    {
        constexpr std::string_view kExrMagic{ "\x76\x2f\x31\x01", 4 };
        if ( bytes.starts_with( kExrMagic ) )
            return true;
        std::string ext = std::filesystem::path( sourceKey ).extension().string();
        std::ranges::transform( ext, ext.begin(),
                                []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );
        return ext == ".exr";
    }

    Common::ResultStr<ExrSourceImage> DecodeExrSource( const std::string_view bytes )
    {
        ExrSourceImage  out;
        ExrMemoryStream stream{ bytes, {} };

        exr_context_initializer_t init = EXR_DEFAULT_CONTEXT_INITIALIZER;
        init.user_data                 = &stream;
        init.read_fn                   = &ExrReadMemory;
        init.size_fn                   = &ExrSizeMemory;
        init.error_handler_fn          = &ExrRecordError;

        exr_context_t         ctxt        = nullptr;
        exr_decode_pipeline_t decoder     = EXR_DECODE_PIPELINE_INITIALIZER;
        bool                  decoderLive = false;

        const auto fail = [&]( exr_result_t rc, std::string_view step )
        {
            const std::string problem = std::format(
                 "OpenEXR {} failed: {}", step,
                 stream.FirstError.empty() ? exr_get_default_error_message( rc ) : stream.FirstError );
            if ( decoderLive )
                exr_decoding_destroy( ctxt, &decoder );
            exr_finish( &ctxt );
            return Common::MakeError<ExrSourceImage>( problem );
        };

        exr_result_t rc = exr_start_read( &ctxt, "<texture source>", &init );
        if ( rc != EXR_ERR_SUCCESS )
            return fail( rc, "header read" );

        exr_storage_t storage = EXR_STORAGE_LAST_TYPE;
        rc                    = exr_get_storage( ctxt, 0, &storage );
        if ( rc != EXR_ERR_SUCCESS )
            return fail( rc, "storage query" );
        if ( storage != EXR_STORAGE_SCANLINE )
        {
            stream.FirstError = storage == EXR_STORAGE_TILED ? "tiled EXR sources are not imported"
                                                             : "deep EXR sources are not imported";
            return fail( EXR_ERR_FEATURE_NOT_IMPLEMENTED, "storage check" );
        }

        exr_attr_box2i_t window{};
        rc = exr_get_data_window( ctxt, 0, &window );
        if ( rc != EXR_ERR_SUCCESS )
            return fail( rc, "data window query" );
        out.Width  = static_cast<uint32_t>( window.max.x - window.min.x + 1 );
        out.Height = static_cast<uint32_t>( window.max.y - window.min.y + 1 );

        const exr_attr_chlist_t* channels = nullptr;
        rc                                = exr_get_channels( ctxt, 0, &channels );
        if ( rc != EXR_ERR_SUCCESS )
            return fail( rc, "channel list query" );
        bool hasColour = false;
        bool hasRgb    = false;
        for ( int c = 0; c < channels->num_channels; ++c )
        {
            const int slot = ExrChannelSlot( channels->entries[c].name.str );
            hasColour |= slot == 0 || slot == 1 || slot == 2 || slot == 4;
            hasRgb |= slot == 0 || slot == 1 || slot == 2;
        }
        if ( !hasColour )
        {
            stream.FirstError = "no R, G, B or Y channel";
            return fail( EXR_ERR_INVALID_ARGUMENT, "channel check" );
        }

        out.Rgba.assign( static_cast<size_t>( out.Width ) * out.Height * 4u, 0.0f );
        for ( size_t i = 3; i < out.Rgba.size(); i += 4 )
            out.Rgba[i] = 1.0f;
        // Luminance-only: decode Y into R, then copy it to G and B below.
        const bool lumaOnly = !hasRgb;

        int32_t linesPerChunk = 0;
        rc                    = exr_get_scanlines_per_chunk( ctxt, 0, &linesPerChunk );
        if ( rc != EXR_ERR_SUCCESS )
            return fail( rc, "chunk size query" );

        const size_t lineStride = static_cast<size_t>( out.Width ) * 4u * sizeof( float );
        // The decoder writes bytes; it decodes into a byte image that is copied into the floats once.
        std::vector<uint8_t> decoded( out.Rgba.size() * sizeof( float ) );
        std::memcpy( decoded.data(), out.Rgba.data(), decoded.size() );
        for ( int y = window.min.y; y <= window.max.y; y += linesPerChunk )
        {
            exr_chunk_info_t chunk{};
            rc = exr_read_scanline_chunk_info( ctxt, 0, y, &chunk );
            if ( rc != EXR_ERR_SUCCESS )
                return fail( rc, std::format( "chunk read at line {}", y ) );
            rc = decoderLive ? exr_decoding_update( ctxt, 0, &chunk, &decoder )
                             : exr_decoding_initialize( ctxt, 0, &chunk, &decoder );
            if ( rc != EXR_ERR_SUCCESS )
                return fail( rc, std::format( "decoder setup at line {}", y ) );
            decoderLive = true;

            uint8_t* row = decoded.data() + static_cast<size_t>( chunk.start_y - window.min.y ) * lineStride;
            for ( int16_t c = 0; c < decoder.channel_count; ++c )
            {
                exr_coding_channel_info_t& ch   = decoder.channels[c];
                int                        slot = ExrChannelSlot( ch.channel_name );
                if ( slot == 4 )
                    slot = lumaOnly ? 0 : -1;
                if ( slot < 0 || ch.x_samples != 1 || ch.y_samples != 1 )
                {
                    ch.decode_to_ptr = nullptr; // read, not kept: a subsampled or unnamed channel
                    continue;
                }
                ch.decode_to_ptr          = row + static_cast<size_t>( slot ) * sizeof( float );
                ch.user_pixel_stride      = static_cast<int32_t>( 4u * sizeof( float ) );
                ch.user_line_stride       = static_cast<int32_t>( lineStride );
                ch.user_data_type         = EXR_PIXEL_FLOAT;
                ch.user_bytes_per_element = static_cast<int16_t>( sizeof( float ) );
            }
            rc = exr_decoding_choose_default_routines( ctxt, 0, &decoder );
            if ( rc != EXR_ERR_SUCCESS )
                return fail( rc, std::format( "decoder choice at line {}", y ) );
            rc = exr_decoding_run( ctxt, 0, &decoder );
            if ( rc != EXR_ERR_SUCCESS )
                return fail( rc, std::format( "decode at line {}", y ) );
        }
        std::memcpy( out.Rgba.data(), decoded.data(), decoded.size() );
        if ( decoderLive )
            exr_decoding_destroy( ctxt, &decoder );
        exr_finish( &ctxt );

        if ( lumaOnly )
            for ( size_t i = 0; i < out.Rgba.size(); i += 4 )
                out.Rgba[i + 1] = out.Rgba[i + 2] = out.Rgba[i];
        return Common::MakeSuccess( std::move( out ) );
    }

    std::vector<unsigned char> QuantiseToUnorm8( const std::span<const float>                     rgba,
                                                 const ::Desert::Core::Formats::TextureColorSpace space )
    {
        const bool                 srgb = space == ::Desert::Core::Formats::TextureColorSpace::SRGB;
        std::vector<unsigned char> bytes( rgba.size() );
        for ( size_t i = 0; i < rgba.size(); ++i )
        {
            const float v = srgb && i % 4 != 3 ? Graphic::LinearToSrgbUnit( rgba[i] ) : rgba[i];
            bytes[i]      = Common::Math::QuantiseUnitToByte( v );
        }
        return bytes;
    }
} // namespace Desert::Editor
