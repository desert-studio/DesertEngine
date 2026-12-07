#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Engine/Assets/CookedTextureLoad.hpp>
#include <Engine/Core/Formats/BlockCompression.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>

#include <Render2DCore/Text/Utf8.hpp>

#include <stb_truetype/stb_truetype.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

// ONE PICTURE, MANY PAINTERS. Everything here is pure and runs on a worker: the platform cover (GDI / Cocoa),
// the Runtime Render2D painter and the Editor preview all show the bytes this file produces, so the hand-off
// from the cover to the first Vulkan present has no visual jump. Blending is done on the sRGB-encoded bytes
// (the picture is a 2D image, as authored; only the accent arrives linear and is encoded once).
namespace Desert::UI
{
    namespace
    {
        constexpr float    kMarginOfHeight   = 0.045f; // safe-area margin
        constexpr float    kTextOfHeight     = 0.024f; // the tip font size
        constexpr float    kLogoOfHeight     = 0.22f;  // logo box height
        constexpr float    kLogoMaxOfWidth   = 0.45f;  // logo box width cap
        constexpr float    kLogoBoxAspect    = 4.0f;   // the box width the layout reserves before the art is known
        constexpr float    kBarOfHeight      = 0.92f;  // the bar's top edge
        constexpr int32_t  kBarPixels        = 4;
        constexpr float    kTipOfWidth       = 0.60f;
        constexpr float    kLineOfText       = 1.3f; // line height over the font size
        constexpr float    kStageOfText      = 0.8f; // stage font over the tip font
        constexpr int32_t  kSpinnerPixels    = 48;
        constexpr int32_t  kSpinnerDots      = 8;
        constexpr double   kSpinnerRevPerSec = 1.2;
        constexpr int32_t  kSpinnerTrail     = 3;     // lit dots: the head and two behind it
        constexpr float    kTrackStrength    = 0.25f; // the unlit bar track / spinner dots over the art
        constexpr float    kShadeStrength    = 0.55f; // the bottom legibility gradient at the window edge
        constexpr uint8_t  kBaseRgb[3]       = { 12, 11, 10 };
        constexpr uint8_t  kTipRgb[3]        = { 238, 232, 222 };
        constexpr uint8_t  kStageRgb[3]      = { 196, 190, 180 };
        constexpr uint32_t kChannels         = 4;

        [[nodiscard]] int32_t Round( float v )
        {
            return static_cast<int32_t>( std::lround( v ) );
        }

        [[nodiscard]] bool StageShown( const Project::LoadingScreenSettings& settings,
                                       const LoadingScreenState&             state )
        {
            if ( state.Stage.empty() )
                return false;
            switch ( settings.ShowStage )
            {
                case Project::LoadingStageVisibility::Always:
                    return true;
                case Project::LoadingStageVisibility::DevOnly:
                    return state.Development;
                case Project::LoadingStageVisibility::Never:
                    return false;
            }
            return false;
        }

        [[nodiscard]] uint8_t EncodeSrgb( float linear )
        {
            const float c       = std::clamp( linear, 0.0f, 1.0f );
            const float encoded = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow( c, 1.0f / 2.4f ) - 0.055f;
            return static_cast<uint8_t>( std::lround( encoded * 255.0f ) );
        }

        [[nodiscard]] uint8_t Mix( uint8_t under, uint8_t over, float alpha )
        {
            return static_cast<uint8_t>(
                 std::lround( under + ( over - under ) * std::clamp( alpha, 0.0f, 1.0f ) ) );
        }

        // The canvas: the picture's RGBA8 rows and the clipped blends every layer uses.
        struct Canvas
        {
            uint32_t              Width = 0, Height = 0;
            std::vector<uint8_t>& Rgba;

            void Blend( int32_t x, int32_t y, const uint8_t rgb[3], float alpha )
            {
                if ( x < 0 || y < 0 || x >= static_cast<int32_t>( Width ) || y >= static_cast<int32_t>( Height ) ||
                     alpha <= 0.0f )
                    return;
                uint8_t* p = &Rgba[( static_cast<size_t>( y ) * Width + static_cast<size_t>( x ) ) * kChannels];
                for ( uint32_t c = 0; c < 3; ++c )
                    p[c] = Mix( p[c], rgb[c], alpha );
            }

            void FillRect( const LoadingRect& r, const uint8_t rgb[3], float alpha )
            {
                for ( int32_t y = r.Y; y < r.Y + r.Height; ++y )
                    for ( int32_t x = r.X; x < r.X + r.Width; ++x )
                        Blend( x, y, rgb, alpha );
            }
        };

        // Bilinear sample of straight-alpha RGBA8 art at continuous texel coordinates.
        [[nodiscard]] std::array<float, 4> Sample( const LoadingArt& art, float u, float v )
        {
            const float   fx = std::clamp( u - 0.5f, 0.0f, static_cast<float>( art.Width - 1 ) );
            const float   fy = std::clamp( v - 0.5f, 0.0f, static_cast<float>( art.Height - 1 ) );
            const int32_t x0 = static_cast<int32_t>( fx ), y0 = static_cast<int32_t>( fy );
            const int32_t x1 = std::min( x0 + 1, static_cast<int32_t>( art.Width ) - 1 );
            const int32_t y1 = std::min( y0 + 1, static_cast<int32_t>( art.Height ) - 1 );
            const float   tx = fx - x0, ty = fy - y0;
            auto          at = [&]( int32_t x, int32_t y, uint32_t c )
            {
                return static_cast<float>(
                     art.Rgba[( static_cast<size_t>( y ) * art.Width + static_cast<size_t>( x ) ) * kChannels +
                              c] );
            };
            std::array<float, 4> out{};
            for ( uint32_t c = 0; c < kChannels; ++c )
            {
                const float top    = at( x0, y0, c ) + ( at( x1, y0, c ) - at( x0, y0, c ) ) * tx;
                const float bottom = at( x0, y1, c ) + ( at( x1, y1, c ) - at( x0, y1, c ) ) * tx;
                out[c]             = top + ( bottom - top ) * ty;
            }
            return out;
        }

        // Draws @p art scaled into @p dest (clipped to the canvas), blended by its own alpha.
        void DrawArt( Canvas& canvas, const LoadingArt& art, const LoadingRect& dest )
        {
            if ( art.Width == 0 || art.Height == 0 || dest.Width <= 0 || dest.Height <= 0 )
                return;
            const float   sx = static_cast<float>( art.Width ) / static_cast<float>( dest.Width );
            const float   sy = static_cast<float>( art.Height ) / static_cast<float>( dest.Height );
            const int32_t y0 = std::max( dest.Y, 0 ),
                          y1 = std::min( dest.Y + dest.Height, int32_t( canvas.Height ) );
            const int32_t x0 = std::max( dest.X, 0 ),
                          x1 = std::min( dest.X + dest.Width, int32_t( canvas.Width ) );
            for ( int32_t y = y0; y < y1; ++y )
            {
                const float v = ( static_cast<float>( y - dest.Y ) + 0.5f ) * sy;
                for ( int32_t x = x0; x < x1; ++x )
                {
                    const auto    texel  = Sample( art, ( static_cast<float>( x - dest.X ) + 0.5f ) * sx, v );
                    const uint8_t rgb[3] = { static_cast<uint8_t>( std::lround( texel[0] ) ),
                                             static_cast<uint8_t>( std::lround( texel[1] ) ),
                                             static_cast<uint8_t>( std::lround( texel[2] ) ) };
                    canvas.Blend( x, y, rgb, texel[3] / 255.0f );
                }
            }
        }

        // Darkens the rows from @p fromY to the bottom edge, growing to kShadeStrength, so text over bright
        // art stays legible.
        void ShadeBottom( Canvas& canvas, int32_t fromY )
        {
            constexpr uint8_t black[3] = { 0, 0, 0 };
            const int32_t     start    = std::clamp( fromY, 0, static_cast<int32_t>( canvas.Height ) );
            const float       span     = std::max( 1.0f, static_cast<float>( canvas.Height ) - start );
            for ( int32_t y = start; y < static_cast<int32_t>( canvas.Height ); ++y )
            {
                const float t = ( static_cast<float>( y - start ) + 0.5f ) / span;
                for ( int32_t x = 0; x < static_cast<int32_t>( canvas.Width ); ++x )
                    canvas.Blend( x, y, black, kShadeStrength * t );
            }
        }

        // One font at one pixel size: measure and draw UTF-8 lines.
        class TextWriter
        {
        public:
            TextWriter( const std::vector<uint8_t>& ttf, float pixels )
            {
                if ( ttf.empty() ||
                     stbtt_InitFont( &m_Font, ttf.data(), stbtt_GetFontOffsetForIndex( ttf.data(), 0 ) ) == 0 )
                    return;
                m_Scale    = stbtt_ScaleForPixelHeight( &m_Font, pixels );
                int ascent = 0, descent = 0, gap = 0;
                stbtt_GetFontVMetrics( &m_Font, &ascent, &descent, &gap );
                m_Ascent = static_cast<float>( ascent ) * m_Scale;
                m_Ready  = true;
            }

            [[nodiscard]] bool Ready() const
            {
                return m_Ready;
            }

            [[nodiscard]] float Measure( const std::string& text ) const
            {
                float    width = 0.0f;
                uint32_t prev  = 0;
                for ( size_t i = 0; i < text.size(); )
                {
                    const uint32_t cp = Text::Utf8Next( text, i );
                    width += Advance( prev, cp );
                    prev = cp;
                }
                return width;
            }

            // Draws @p text with its top-left at (x, top); a one-pixel-scaled drop shadow first.
            void Draw( Canvas& canvas, const std::string& text, float x, int32_t top, const uint8_t rgb[3] ) const
            {
                constexpr uint8_t black[3] = { 0, 0, 0 };
                const int32_t     shadow   = std::max( 1, Round( m_Ascent / 14.0f ) );
                DrawPass( canvas, text, x + shadow, top + shadow, black, 0.6f );
                DrawPass( canvas, text, x, top, rgb, 1.0f );
            }

        private:
            [[nodiscard]] float Advance( uint32_t prev, uint32_t cp ) const
            {
                int advance = 0, bearing = 0;
                stbtt_GetCodepointHMetrics( &m_Font, static_cast<int>( cp ), &advance, &bearing );
                const int kern = prev != 0 ? stbtt_GetCodepointKernAdvance( &m_Font, static_cast<int>( prev ),
                                                                            static_cast<int>( cp ) )
                                           : 0;
                return static_cast<float>( advance + kern ) * m_Scale;
            }

            void DrawPass( Canvas& canvas, const std::string& text, float x, int32_t top, const uint8_t rgb[3],
                           float strength ) const
            {
                const int32_t        baseline = top + Round( m_Ascent );
                float                pen      = x;
                uint32_t             prev     = 0;
                std::vector<uint8_t> glyph;
                for ( size_t i = 0; i < text.size(); )
                {
                    const uint32_t cp = Text::Utf8Next( text, i );
                    if ( prev != 0 )
                        pen += static_cast<float>( stbtt_GetCodepointKernAdvance(
                                    &m_Font, static_cast<int>( prev ), static_cast<int>( cp ) ) ) *
                               m_Scale;
                    const float shift = pen - std::floor( pen );
                    int         x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                    stbtt_GetCodepointBitmapBoxSubpixel( &m_Font, static_cast<int>( cp ), m_Scale, m_Scale, shift,
                                                         0.0f, &x0, &y0, &x1, &y1 );
                    const int w = x1 - x0, h = y1 - y0;
                    if ( w > 0 && h > 0 )
                    {
                        glyph.assign( static_cast<size_t>( w ) * static_cast<size_t>( h ), 0 );
                        stbtt_MakeCodepointBitmapSubpixel( &m_Font, glyph.data(), w, h, w, m_Scale, m_Scale, shift,
                                                           0.0f, static_cast<int>( cp ) );
                        const int32_t left = static_cast<int32_t>( std::floor( pen ) ) + x0;
                        for ( int gy = 0; gy < h; ++gy )
                            for ( int gx = 0; gx < w; ++gx )
                                canvas.Blend( left + gx, baseline + y0 + gy, rgb,
                                              strength * glyph[static_cast<size_t>( gy ) * w + gx] / 255.0f );
                    }
                    int advance = 0, bearing = 0;
                    stbtt_GetCodepointHMetrics( &m_Font, static_cast<int>( cp ), &advance, &bearing );
                    pen += static_cast<float>( advance ) * m_Scale;
                    prev = cp;
                }
            }

            stbtt_fontinfo m_Font{};
            float          m_Scale  = 0.0f;
            float          m_Ascent = 0.0f;
            bool           m_Ready  = false;
        };

        // Greedy word wrap into at most @p maxLines lines of @p width pixels; the last line is cut with an
        // ellipsis when the text does not fit.
        [[nodiscard]] std::vector<std::string> Wrap( const TextWriter& writer, const std::string& text,
                                                     float width, size_t maxLines )
        {
            std::vector<std::string> words;
            for ( size_t start = 0; start < text.size(); )
            {
                const size_t end  = text.find( ' ', start );
                const size_t stop = end == std::string::npos ? text.size() : end;
                if ( stop > start )
                    words.push_back( text.substr( start, stop - start ) );
                start = stop + 1;
            }
            std::vector<std::string> lines;
            std::string              line;
            size_t                   next = 0;
            for ( ; next < words.size(); ++next )
            {
                const std::string candidate = line.empty() ? words[next] : line + ' ' + words[next];
                if ( line.empty() || writer.Measure( candidate ) <= width )
                {
                    line = candidate;
                    continue;
                }
                lines.push_back( line );
                if ( lines.size() == maxLines )
                    break;
                line = words[next];
            }
            if ( lines.size() < maxLines && !line.empty() )
            {
                lines.push_back( line );
                next = words.size();
            }
            if ( next < words.size() && !lines.empty() )
            {
                std::string& last = lines.back();
                while ( !last.empty() && writer.Measure( last + "..." ) > width )
                {
                    const size_t cut = last.find_last_of( ' ' );
                    last.resize( cut == std::string::npos ? 0 : cut );
                }
                last += "...";
            }
            return lines;
        }

        [[nodiscard]] Common::ResultStr<std::filesystem::path> ResolveArtPath( const std::string&           path,
                                                                               const std::filesystem::path& root )
        {
            constexpr std::string_view kAssetsTag = "assets:";
            if ( path.rfind( kAssetsTag, 0 ) == 0 )
                return Common::MakeSuccess( ( root / path.substr( kAssetsTag.size() ) ).lexically_normal() );
            std::filesystem::path absolute( path );
            if ( absolute.is_absolute() )
                return Common::MakeSuccess( absolute.lexically_normal() );
            return Common::MakeFormattedError<std::filesystem::path>(
                 "loading screen art '{}' is neither an 'assets:' key nor an absolute path", path );
        }
    } // namespace

    LoadingScreenLayout ComputeLoadingScreenLayout( const Project::LoadingScreenSettings& settings, uint32_t width,
                                                    uint32_t height, const LoadingScreenState& state )
    {
        LoadingScreenLayout layout;
        const float         w      = static_cast<float>( width );
        const float         h      = static_cast<float>( height );
        const int32_t       margin = Round( kMarginOfHeight * h );
        layout.TextPixels          = static_cast<uint32_t>( std::max( 1, Round( kTextOfHeight * h ) ) );
        const int32_t line         = Round( kLineOfText * static_cast<float>( layout.TextPixels ) );
        const int32_t barY         = Round( kBarOfHeight * h );

        layout.Background = { 0, 0, static_cast<int32_t>( width ), static_cast<int32_t>( height ) };

        const int32_t logoH = Round( kLogoOfHeight * h );
        layout.Logo = { margin, margin, std::min( Round( kLogoBoxAspect * logoH ), Round( kLogoMaxOfWidth * w ) ),
                        logoH };

        if ( settings.Progress == Project::LoadingProgressStyle::Bar )
            layout.Bar = { 0, barY, static_cast<int32_t>( width ), kBarPixels };
        if ( settings.Progress == Project::LoadingProgressStyle::Spinner )
            layout.Spinner = { static_cast<int32_t>( width ) - margin - kSpinnerPixels,
                               barY + kBarPixels / 2 - kSpinnerPixels / 2, kSpinnerPixels, kSpinnerPixels };

        // The text rows sit above the bar line, half a margin clear of it.
        const int32_t textBottom = barY - margin / 2;
        if ( !settings.Tips.empty() )
            layout.Tip = { margin, textBottom - 2 * line, Round( kTipOfWidth * w ) - margin, 2 * line };
        if ( StageShown( settings, state ) )
        {
            const int32_t left  = Round( kTipOfWidth * w ) + margin;
            const int32_t right = static_cast<int32_t>( width ) - margin -
                                  ( layout.Spinner.Width > 0 ? layout.Spinner.Width + margin / 2 : 0 );
            layout.Stage = { left, textBottom - line, std::max( 0, right - left ), line };
        }
        return layout;
    }

    Common::ResultStr<std::shared_ptr<const LoadingArt>>
    DecodeLoadingArt( const Project::LoadingArtRef& ref, const std::filesystem::path& assetsRoot )
    {
        using Result = std::shared_ptr<const LoadingArt>;
        auto path    = ResolveArtPath( ref.Path, assetsRoot );
        if ( !path )
            return Common::MakeError<Result>( path.GetError() );
        const std::filesystem::path file = path.GetValue();

        auto cooked = Assets::ReadCookedTexture( file );
        if ( !cooked )
            return Common::MakeFormattedError<Result>( "loading screen art '{}': {}", file.string(),
                                                       cooked.GetError() );
        const Graphic::CookedTexture2D& texture = cooked.GetValue();
        if ( texture.Levels.empty() || texture.Width == 0 || texture.Height == 0 )
            return Common::MakeFormattedError<Result>( "loading screen art '{}' holds no mip 0", file.string() );

        const unsigned char* base  = nullptr;
        size_t               bytes = 0;
        if ( const auto* owned = std::get_if<std::vector<unsigned char>>( &texture.Pixels ) )
        {
            base  = owned->data();
            bytes = owned->size();
        }
        else if ( const std::byte* raw = Core::Formats::GetRawData( texture.Pixels ) )
        {
            base  = reinterpret_cast<const unsigned char*>( raw );
            bytes = static_cast<size_t>( texture.Levels.front().ByteOffset + texture.Levels.front().ByteSize );
        }
        // Levels[0] is mip 0 (the container stores the smallest level first in bytes, not in the table).
        const Core::Formats::MipLevelSpan& mip0 = texture.Levels.front();
        if ( base == nullptr || mip0.ByteOffset + mip0.ByteSize > bytes )
            return Common::MakeFormattedError<Result>(
                 "loading screen art '{}': mip 0 lies outside its pixel data", file.string() );
        const unsigned char* level = base + mip0.ByteOffset;
        const size_t         size  = static_cast<size_t>( mip0.ByteSize );

        auto art            = std::make_shared<LoadingArt>();
        art->Width          = texture.Width;
        art->Height         = texture.Height;
        const size_t pixels = static_cast<size_t>( texture.Width ) * texture.Height;
        if ( Core::Formats::IsBlockCompressed( texture.Format ) )
        {
            auto decoded = Core::Formats::BlockDecompressImage( texture.Width, texture.Height, texture.Format,
                                                                Core::Formats::ImageFormat::RGBA8F, level, size );
            if ( !decoded )
                return Common::MakeFormattedError<Result>( "loading screen art '{}': {}", file.string(),
                                                           decoded.GetError() );
            art->Rgba = decoded.ExtractValue();
        }
        else if ( texture.Format == Core::Formats::ImageFormat::RGBA8F ||
                  texture.Format == Core::Formats::ImageFormat::BGRA8F )
        {
            if ( size < pixels * kChannels )
                return Common::MakeFormattedError<Result>( "loading screen art '{}': mip 0 is {} bytes, {} needed",
                                                           file.string(), size, pixels * kChannels );
            art->Rgba.assign( level, level + pixels * kChannels );
            if ( texture.Format == Core::Formats::ImageFormat::BGRA8F )
                for ( size_t i = 0; i < pixels; ++i )
                    std::swap( art->Rgba[i * kChannels], art->Rgba[i * kChannels + 2] );
        }
        else
            return Common::MakeFormattedError<Result>(
                 "loading screen art '{}': pixel format {} is neither block compressed nor RGBA8/BGRA8",
                 file.string(), static_cast<int>( texture.Format ) );

        if ( art->Rgba.size() != pixels * kChannels )
            return Common::MakeFormattedError<Result>( "loading screen art '{}' decoded to {} bytes, {} expected",
                                                       file.string(), art->Rgba.size(), pixels * kChannels );
        return Common::MakeSuccess( Result( std::move( art ) ) );
    }

    LoadingScreenPicture ComposeLoadingScreen( const Project::LoadingScreenSettings& settings,
                                               const LoadingScreenArt& art, uint32_t width, uint32_t height,
                                               const LoadingScreenState& state, uint64_t revision )
    {
        LoadingScreenPicture picture;
        picture.Width    = width;
        picture.Height   = height;
        picture.Revision = revision;
        picture.Layout   = ComputeLoadingScreenLayout( settings, width, height, state );
        picture.Rgba.resize( static_cast<size_t>( width ) * height * kChannels );
        for ( size_t i = 0; i < picture.Rgba.size(); i += kChannels )
        {
            picture.Rgba[i + 0] = kBaseRgb[0];
            picture.Rgba[i + 1] = kBaseRgb[1];
            picture.Rgba[i + 2] = kBaseRgb[2];
            picture.Rgba[i + 3] = 255;
        }
        if ( width == 0 || height == 0 )
            return picture;

        Canvas               canvas{ width, height, picture.Rgba };
        LoadingScreenLayout& layout = picture.Layout;

        // Cover fit: the art fills the window, centred, the overflow clipped.
        if ( art.Background && art.Background->Width > 0 && art.Background->Height > 0 )
        {
            const float scale =
                 std::max( static_cast<float>( width ) / static_cast<float>( art.Background->Width ),
                           static_cast<float>( height ) / static_cast<float>( art.Background->Height ) );
            const int32_t dw  = Round( static_cast<float>( art.Background->Width ) * scale );
            const int32_t dh  = Round( static_cast<float>( art.Background->Height ) * scale );
            layout.Background = { ( static_cast<int32_t>( width ) - dw ) / 2,
                                  ( static_cast<int32_t>( height ) - dh ) / 2, dw, dh };
            DrawArt( canvas, *art.Background, layout.Background );
        }

        // The logo keeps its aspect inside the reserved box, anchored top-left.
        if ( art.Logo && art.Logo->Width > 0 && art.Logo->Height > 0 )
        {
            const float   aspect = static_cast<float>( art.Logo->Width ) / static_cast<float>( art.Logo->Height );
            const int32_t maxW   = Round( kLogoMaxOfWidth * static_cast<float>( width ) );
            int32_t       logoH  = layout.Logo.Height;
            int32_t       logoW  = Round( aspect * static_cast<float>( logoH ) );
            if ( logoW > maxW )
            {
                logoW = maxW;
                logoH = Round( static_cast<float>( maxW ) / aspect );
            }
            layout.Logo = { layout.Logo.X, layout.Logo.Y, logoW, logoH };
            DrawArt( canvas, *art.Logo, layout.Logo );
        }
        else
            layout.Logo = {};

        const int32_t shadeFrom =
             layout.Tip.Height > 0 ? layout.Tip.Y - layout.Tip.Height : static_cast<int32_t>( height ) * 3 / 4;
        ShadeBottom( canvas, shadeFrom );

        // The unlit motion parts are baked: the bar track and the spinner's dots. The painters draw only the lit
        // part over them.
        const uint8_t accent[3] = { EncodeSrgb( settings.Accent.r ), EncodeSrgb( settings.Accent.g ),
                                    EncodeSrgb( settings.Accent.b ) };
        canvas.FillRect( layout.Bar, accent, kTrackStrength );
        if ( layout.Spinner.Width > 0 )
        {
            // All eight dots, unlit: the motion at every phase covers them.
            for ( int32_t i = 0; i < kSpinnerDots; ++i )
            {
                const double ms  = ( static_cast<double>( i ) / kSpinnerDots ) / kSpinnerRevPerSec * 1000.0 + 0.5;
                const auto   lit = LoadingScreenMotion( layout, settings, 0.0f, ms );
                if ( !lit.empty() )
                    canvas.FillRect( lit.front(), accent, kTrackStrength );
            }
        }

        const TextWriter tipWriter( art.FontTtf, static_cast<float>( layout.TextPixels ) );
        if ( tipWriter.Ready() && layout.Tip.Height > 0 )
        {
            const std::string& tip   = settings.Tips[state.TipIndex % settings.Tips.size()];
            const int32_t      line  = layout.Tip.Height / 2;
            const auto         lines = Wrap( tipWriter, tip, static_cast<float>( layout.Tip.Width ), 2 );
            // Bottom-aligned: a one-line tip sits on the lower row, next to the stage line.
            int32_t top = layout.Tip.Y + layout.Tip.Height - static_cast<int32_t>( lines.size() ) * line +
                          ( line - static_cast<int32_t>( layout.TextPixels ) ) / 2;
            for ( const std::string& text : lines )
            {
                tipWriter.Draw( canvas, text, static_cast<float>( layout.Tip.X ), top, kTipRgb );
                top += line;
            }
        }

        const TextWriter stageWriter( art.FontTtf, kStageOfText * static_cast<float>( layout.TextPixels ) );
        if ( stageWriter.Ready() && layout.Stage.Width > 0 )
        {
            const auto lines = Wrap( stageWriter, state.Stage, static_cast<float>( layout.Stage.Width ), 1 );
            if ( !lines.empty() )
            {
                const float   textW = stageWriter.Measure( lines.front() );
                const float   x     = static_cast<float>( layout.Stage.X + layout.Stage.Width ) - textW;
                const int32_t top =
                     layout.Stage.Y +
                     ( layout.Stage.Height - Round( kStageOfText * static_cast<float>( layout.TextPixels ) ) ) / 2;
                stageWriter.Draw( canvas, lines.front(), x, top, kStageRgb );
            }
        }
        return picture;
    }

    std::vector<LoadingRect> LoadingScreenMotion( const LoadingScreenLayout&            layout,
                                                  const Project::LoadingScreenSettings& settings, float fraction,
                                                  double ms )
    {
        std::vector<LoadingRect> rects;
        if ( settings.Progress == Project::LoadingProgressStyle::Bar && layout.Bar.Width > 0 )
        {
            const int32_t filled =
                 Round( std::clamp( fraction, 0.0f, 1.0f ) * static_cast<float>( layout.Bar.Width ) );
            if ( filled > 0 )
                rects.push_back( { layout.Bar.X, layout.Bar.Y, filled, layout.Bar.Height } );
        }
        if ( settings.Progress == Project::LoadingProgressStyle::Spinner && layout.Spinner.Width > 0 )
        {
            const float   size   = static_cast<float>( layout.Spinner.Width );
            const int32_t dot    = std::max( 2, Round( size * 0.15f ) );
            const float   radius = size * 0.5f - static_cast<float>( dot ) * 0.5f;
            const float   cx     = static_cast<float>( layout.Spinner.X ) + size * 0.5f;
            const float   cy     = static_cast<float>( layout.Spinner.Y ) + size * 0.5f;
            const auto    head   = static_cast<int64_t>(
                 std::floor( std::max( 0.0, ms ) / 1000.0 * kSpinnerRevPerSec * kSpinnerDots ) );
            for ( int32_t k = 0; k < kSpinnerTrail; ++k )
            {
                const int64_t index = ( ( head - k ) % kSpinnerDots + kSpinnerDots ) % kSpinnerDots;
                const float angle = static_cast<float>( index ) / kSpinnerDots * 2.0f * std::numbers::pi_v<float> -
                                    std::numbers::pi_v<float> * 0.5f;
                rects.push_back( { Round( cx + radius * std::cos( angle ) - dot * 0.5f ),
                                   Round( cy + radius * std::sin( angle ) - dot * 0.5f ), dot, dot } );
            }
        }
        return rects;
    }
} // namespace Desert::UI
