#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Engine/Assets/CookedTextureLoad.hpp>
#include <Engine/Core/Formats/BlockCompression.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>

#include <Render2DCore/Text/Utf8.hpp>

#include <Common/Core/JobSystem.hpp>

#include <stb_truetype/stb_truetype.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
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
        constexpr size_t   kBandRows         = 64;  // picture rows per backdrop band (16 bands at 1009 rows)
        constexpr size_t   kBandBlockRows    = 16;  // block rows per art decode band (64 texel rows)
        constexpr uint32_t kUnit             = 256; // fixed-point one of a bilinear weight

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

        // The canvas: the picture's RGBA8 rows and the clipped blends every layer uses. A row band of the backdrop
        // is a canvas over rows [RowBegin, RowEnd) only, so the bands share no write.
        struct Canvas
        {
            uint32_t              Width = 0, Height = 0;
            std::vector<uint8_t>& Rgba;
            int32_t               RowBegin = 0, RowEnd = 0; ///< the rows it may write; RowEnd <= Height

            void Blend( int32_t x, int32_t y, const uint8_t rgb[3], float alpha )
            {
                if ( x < 0 || y < RowBegin || x >= static_cast<int32_t>( Width ) || y >= RowEnd || alpha <= 0.0f )
                    return;
                uint8_t* p = &Rgba[( static_cast<size_t>( y ) * Width + static_cast<size_t>( x ) ) * kChannels];
                for ( uint32_t c = 0; c < 3; ++c )
                    p[c] = Mix( p[c], rgb[c], alpha );
            }

            void FillRect( const LoadingRect& r, const uint8_t rgb[3], float alpha )
            {
                const int32_t y0 = std::max( r.Y, RowBegin ), y1 = std::min( r.Y + r.Height, RowEnd );
                for ( int32_t y = y0; y < y1; ++y )
                    for ( int32_t x = r.X; x < r.X + r.Width; ++x )
                        Blend( x, y, rgb, alpha );
            }
        };

        // The bilinear cover of one image over its destination rect, set up once per backdrop: the two source
        // columns and the fixed-point weight of every destination column, so a band only looks its rows up and
        // blends in integers.
        struct ArtPlan
        {
            const LoadingArt*     Art = nullptr;
            LoadingRect           Dest;
            int32_t               X0 = 0, X1 = 0; ///< destination columns, clipped to the canvas; empty = no draw
            float                 ScaleY = 0.0f;  ///< source rows per destination row
            std::vector<uint32_t> Left, Right;    ///< byte offsets of the two source texels within a source row
            std::vector<uint32_t> Weight;         ///< the right texel's weight, 0..kUnit
        };

        [[nodiscard]] ArtPlan PlanArt( const LoadingArt& art, const LoadingRect& dest, uint32_t canvasWidth )
        {
            ArtPlan plan;
            plan.Art  = &art;
            plan.Dest = dest;
            if ( art.Width == 0 || art.Height == 0 || dest.Width <= 0 || dest.Height <= 0 )
                return plan;
            const float sx = static_cast<float>( art.Width ) / static_cast<float>( dest.Width );
            plan.ScaleY    = static_cast<float>( art.Height ) / static_cast<float>( dest.Height );
            plan.X0        = std::max( dest.X, 0 );
            plan.X1 = std::max( plan.X0, std::min( dest.X + dest.Width, static_cast<int32_t>( canvasWidth ) ) );
            const size_t columns = static_cast<size_t>( plan.X1 - plan.X0 );
            plan.Left.reserve( columns );
            plan.Right.reserve( columns );
            plan.Weight.reserve( columns );
            for ( int32_t x = plan.X0; x < plan.X1; ++x )
            {
                const float    fx = std::clamp( ( static_cast<float>( x - dest.X ) + 0.5f ) * sx - 0.5f, 0.0f,
                                                static_cast<float>( art.Width - 1 ) );
                const uint32_t x0 = static_cast<uint32_t>( fx );
                const uint32_t x1 = std::min( x0 + 1, art.Width - 1 );
                plan.Left.push_back( x0 * kChannels );
                plan.Right.push_back( x1 * kChannels );
                plan.Weight.push_back(
                     static_cast<uint32_t>( std::lround( ( fx - static_cast<float>( x0 ) ) * kUnit ) ) );
            }
            return plan;
        }

        // Draws the planned image into the canvas rows (clipped), blended by its own straight alpha.
        void DrawArt( Canvas& canvas, const ArtPlan& plan )
        {
            if ( plan.X0 >= plan.X1 )
                return;
            const LoadingArt& art    = *plan.Art;
            const size_t      artRow = static_cast<size_t>( art.Width ) * kChannels;
            const int32_t     y0     = std::max( plan.Dest.Y, canvas.RowBegin );
            const int32_t     y1     = std::min( plan.Dest.Y + plan.Dest.Height, canvas.RowEnd );
            const size_t      count  = plan.Weight.size();
            for ( int32_t y = y0; y < y1; ++y )
            {
                const float fy = std::clamp( ( static_cast<float>( y - plan.Dest.Y ) + 0.5f ) * plan.ScaleY - 0.5f,
                                             0.0f, static_cast<float>( art.Height - 1 ) );
                const uint32_t sy0 = static_cast<uint32_t>( fy );
                const uint32_t sy1 = std::min( sy0 + 1, art.Height - 1 );
                const uint32_t wy =
                     static_cast<uint32_t>( std::lround( ( fy - static_cast<float>( sy0 ) ) * kUnit ) );
                const uint8_t* top    = art.Rgba.data() + sy0 * artRow;
                const uint8_t* bottom = art.Rgba.data() + sy1 * artRow;
                uint8_t*       out =
                     canvas.Rgba.data() +
                     ( static_cast<size_t>( y ) * canvas.Width + static_cast<size_t>( plan.X0 ) ) * kChannels;
                for ( size_t i = 0; i < count; ++i, out += kChannels )
                {
                    const uint32_t wx = plan.Weight[i], l = plan.Left[i], r = plan.Right[i];
                    uint32_t       texel[kChannels];
                    for ( uint32_t c = 0; c < kChannels; ++c )
                    {
                        const uint32_t upper = top[l + c] * ( kUnit - wx ) + top[r + c] * wx;
                        const uint32_t lower = bottom[l + c] * ( kUnit - wx ) + bottom[r + c] * wx;
                        texel[c] = ( upper * ( kUnit - wy ) + lower * wy + kUnit * kUnit / 2 ) / ( kUnit * kUnit );
                    }
                    const uint32_t alpha = texel[3];
                    if ( alpha == 0 )
                        continue;
                    for ( uint32_t c = 0; c < 3; ++c )
                        out[c] = alpha == 255 ? static_cast<uint8_t>( texel[c] )
                                              : static_cast<uint8_t>(
                                                     ( out[c] * ( 255 - alpha ) + texel[c] * alpha + 127 ) / 255 );
                }
            }
        }

        // Darkens the rows from @p fromY to the bottom edge, growing to kShadeStrength, so text over bright
        // art stays legible. One blend per row, so a row is a 256-entry table lookup per channel.
        void ShadeBottom( Canvas& canvas, int32_t fromY )
        {
            const int32_t            start = std::clamp( fromY, 0, static_cast<int32_t>( canvas.Height ) );
            const float              span  = std::max( 1.0f, static_cast<float>( canvas.Height ) - start );
            std::array<uint8_t, 256> darken{};
            for ( int32_t y = std::max( start, canvas.RowBegin ); y < canvas.RowEnd; ++y )
            {
                const float alpha = kShadeStrength * ( static_cast<float>( y - start ) + 0.5f ) / span;
                for ( uint32_t v = 0; v < darken.size(); ++v )
                    darken[v] = Mix( static_cast<uint8_t>( v ), 0, alpha );
                uint8_t* p = canvas.Rgba.data() + static_cast<size_t>( y ) * canvas.Width * kChannels;
                for ( uint32_t x = 0; x < canvas.Width; ++x, p += kChannels )
                {
                    p[0] = darken[p[0]];
                    p[1] = darken[p[1]];
                    p[2] = darken[p[2]];
                }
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
            // Bands of whole block rows: a band is one contiguous byte range of mip 0 and one contiguous run of
            // picture rows, so the bands share no write. High: a visible screen waits on this art.
            const uint32_t blockHeight   = Core::Formats::GetTexelBlock( texture.Format ).Height;
            const uint32_t blockRows     = Core::Formats::BlocksDown( texture.Height, texture.Format );
            const size_t   blockRowBytes = Core::Formats::CalculateRowPitch( texture.Width, texture.Format );
            if ( static_cast<size_t>( blockRows ) * blockRowBytes != size )
                return Common::MakeFormattedError<Result>( "loading screen art '{}': mip 0 is {} bytes, {} needed",
                                                           file.string(), size,
                                                           static_cast<size_t>( blockRows ) * blockRowBytes );
            art->Rgba.resize( pixels * kChannels );
            std::vector<std::string> errors( ( blockRows + kBandBlockRows - 1 ) / kBandBlockRows );
            Common::JobSystem::Get().ParallelRanges(
                 blockRows, kBandBlockRows,
                 [&]( size_t begin, size_t end )
                 {
                     const uint32_t rowBegin = static_cast<uint32_t>( begin ) * blockHeight;
                     const uint32_t rowEnd =
                          std::min( static_cast<uint32_t>( end ) * blockHeight, texture.Height );
                     auto decoded = Core::Formats::BlockDecompressImage(
                          texture.Width, rowEnd - rowBegin, texture.Format, Core::Formats::ImageFormat::RGBA8F,
                          level + begin * blockRowBytes, ( end - begin ) * blockRowBytes );
                     const size_t offset = static_cast<size_t>( rowBegin ) * texture.Width * kChannels;
                     const size_t bytes  = static_cast<size_t>( rowEnd - rowBegin ) * texture.Width * kChannels;
                     if ( !decoded )
                         errors[begin / kBandBlockRows] =
                              std::format( "rows {}-{}: {}", rowBegin, rowEnd - 1, decoded.GetError() );
                     else if ( decoded.GetValue().size() != bytes )
                         errors[begin / kBandBlockRows] =
                              std::format( "rows {}-{} decoded to {} bytes, {} expected", rowBegin, rowEnd - 1,
                                           decoded.GetValue().size(), bytes );
                     else
                         std::memcpy( art->Rgba.data() + offset, decoded.GetValue().data(), bytes );
                 },
                 Common::JobPriority::High );
            for ( const std::string& error : errors )
                if ( !error.empty() )
                    return Common::MakeFormattedError<Result>( "loading screen art '{}': {}", file.string(),
                                                               error );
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

    LoadingScreenBackdrop ComposeLoadingBackdrop( const Project::LoadingScreenSettings& settings,
                                                  const LoadingScreenArt& art, uint32_t width, uint32_t height )
    {
        LoadingScreenBackdrop backdrop;
        backdrop.Width  = width;
        backdrop.Height = height;
        // The state-free layer: the stage rect is the only one a state moves, and the overlay places it.
        backdrop.Layout = ComputeLoadingScreenLayout( settings, width, height, LoadingScreenState{} );
        if ( width == 0 || height == 0 )
            return backdrop;
        backdrop.Rgba.resize( static_cast<size_t>( width ) * height * kChannels );
        LoadingScreenLayout& layout = backdrop.Layout;

        // Cover fit: the art fills the window, centred, the overflow clipped.
        ArtPlan background;
        if ( art.Background && art.Background->Width > 0 && art.Background->Height > 0 )
        {
            const float scale =
                 std::max( static_cast<float>( width ) / static_cast<float>( art.Background->Width ),
                           static_cast<float>( height ) / static_cast<float>( art.Background->Height ) );
            const int32_t dw  = Round( static_cast<float>( art.Background->Width ) * scale );
            const int32_t dh  = Round( static_cast<float>( art.Background->Height ) * scale );
            layout.Background = { ( static_cast<int32_t>( width ) - dw ) / 2,
                                  ( static_cast<int32_t>( height ) - dh ) / 2, dw, dh };
            background        = PlanArt( *art.Background, layout.Background, width );
        }

        // The logo keeps its aspect inside the reserved box, anchored top-left.
        ArtPlan logo;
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
            logo        = PlanArt( *art.Logo, layout.Logo, width );
        }
        else
            layout.Logo = {};

        const int32_t shadeFrom =
             layout.Tip.Height > 0 ? layout.Tip.Y - layout.Tip.Height : static_cast<int32_t>( height ) * 3 / 4;

        // The unlit motion parts are baked: the bar track and the spinner's dots. The painters draw only the lit
        // part over them.
        const uint8_t accent[3] = { EncodeSrgb( settings.Accent.r ), EncodeSrgb( settings.Accent.g ),
                                    EncodeSrgb( settings.Accent.b ) };
        std::vector<LoadingRect> dots;
        if ( layout.Spinner.Width > 0 )
        {
            // All eight dots, unlit: the motion at every phase covers them.
            for ( int32_t i = 0; i < kSpinnerDots; ++i )
            {
                const double ms  = ( static_cast<double>( i ) / kSpinnerDots ) / kSpinnerRevPerSec * 1000.0 + 0.5;
                const auto   lit = LoadingScreenMotion( layout, settings, 0.0f, ms );
                if ( !lit.empty() )
                    dots.push_back( lit.front() );
            }
        }

        // Row bands: a band owns rows [begin, end) and draws every layer there in the single-threaded order, so
        // no write is shared and the bytes do not depend on the banding.
        Common::JobSystem::Get().ParallelRanges(
             height, kBandRows,
             [&]( size_t begin, size_t end )
             {
                 Canvas   canvas{ width, height, backdrop.Rgba, static_cast<int32_t>( begin ),
                                static_cast<int32_t>( end ) };
                 uint8_t* base = backdrop.Rgba.data() + begin * width * kChannels;
                 for ( size_t i = 0; i < ( end - begin ) * width; ++i, base += kChannels )
                 {
                     base[0] = kBaseRgb[0];
                     base[1] = kBaseRgb[1];
                     base[2] = kBaseRgb[2];
                     base[3] = 255;
                 }
                 DrawArt( canvas, background );
                 DrawArt( canvas, logo );
                 ShadeBottom( canvas, shadeFrom );
                 canvas.FillRect( layout.Bar, accent, kTrackStrength );
                 for ( const LoadingRect& dot : dots )
                     canvas.FillRect( dot, accent, kTrackStrength );
             },
             Common::JobPriority::High );
        return backdrop;
    }

    LoadingScreenPicture ComposeLoadingOverlay( const Project::LoadingScreenSettings& settings,
                                                const LoadingScreenArt& art, const LoadingScreenBackdrop& backdrop,
                                                const LoadingScreenState& state, uint64_t revision )
    {
        LoadingScreenPicture picture;
        picture.Width    = backdrop.Width;
        picture.Height   = backdrop.Height;
        picture.Revision = revision;
        picture.Layout   = backdrop.Layout;
        picture.Layout.Stage =
             ComputeLoadingScreenLayout( settings, backdrop.Width, backdrop.Height, state ).Stage;
        picture.Rgba = backdrop.Rgba;
        if ( picture.Width == 0 || picture.Height == 0 )
            return picture;

        Canvas canvas{ picture.Width, picture.Height, picture.Rgba, 0, static_cast<int32_t>( picture.Height ) };
        const LoadingScreenLayout& layout = picture.Layout;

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

    LoadingScreenPicture ComposeLoadingScreen( const Project::LoadingScreenSettings& settings,
                                               const LoadingScreenArt& art, uint32_t width, uint32_t height,
                                               const LoadingScreenState& state, uint64_t revision )
    {
        return ComposeLoadingOverlay( settings, art, ComposeLoadingBackdrop( settings, art, width, height ), state,
                                      revision );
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
