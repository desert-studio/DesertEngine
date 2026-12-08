#include <Engine/UI/LoadingScreen/LoadingScreenPainter.hpp>

#include <Common/Core/Core.hpp>

#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <Render2DCore/DrawList2D.hpp>

#include <glm/glm.hpp>

namespace Desert::UI
{
    Common::BoolResultStr LoadingScreenPainter::Upload( const LoadingScreenPicture& picture )
    {
        if ( m_Texture && picture.Revision == m_Revision )
            return BOOLSUCCESS;
        if ( picture.Width == 0 || picture.Height == 0 ||
             picture.Rgba.size() != static_cast<size_t>( picture.Width ) * picture.Height * 4u )
            return Common::MakeFormattedError<bool>( "the loading screen picture {}x{} holds {} bytes",
                                                     picture.Width, picture.Height, picture.Rgba.size() );

        Core::Formats::Image2DSpecification spec = {
             .Tag        = "LoadingScreen",
             .Width      = picture.Width,
             .Height     = picture.Height,
             .Format     = Core::Formats::ImageFormat::RGBA8F,
             .Mips       = 1,
             .Data       = std::vector<unsigned char>( picture.Rgba.begin(), picture.Rgba.end() ),
             .Usage      = Core::Formats::Image2DUsage::Image2D,
             .Properties = Core::Formats::ImageProperties::Sample,
             .ColorSpace = Core::Formats::TextureColorSpace::SRGB,
        };
        const Graphic::ResourceAttributionScope owned( Graphic::ResourceOwner::UserInterface );
        auto                                    texture = Graphic::Image2D::Create( spec );
        if ( !texture )
            return Common::MakeFormattedError<bool>( "the loading screen texture {}x{} could not be created",
                                                     picture.Width, picture.Height );
        m_Texture  = std::move( texture );
        m_Layout   = picture.Layout;
        m_Width    = picture.Width;
        m_Height   = picture.Height;
        m_Revision = picture.Revision;
        return BOOLSUCCESS;
    }

    void LoadingScreenPainter::Draw( Graphic::Render2D::DrawList2D& list, float width, float height,
                                     const Project::LoadingScreenSettings& settings, float fraction, double ms,
                                     float alpha ) const
    {
        if ( !m_Texture || alpha <= 0.0f )
            return;
        list.AddImage( m_Texture.get(), { 0.0f, 0.0f }, { width, height }, { 0.0f, 0.0f }, { 1.0f, 1.0f },
                       glm::vec4( 1.0f, 1.0f, 1.0f, alpha ) );

        // The motion is laid out in the picture's pixels; a window resized since the compose stretches both.
        const float     sx = width / static_cast<float>( m_Width );
        const float     sy = height / static_cast<float>( m_Height );
        const glm::vec4 accent( settings.Accent.r, settings.Accent.g, settings.Accent.b,
                                settings.Accent.a * alpha );
        for ( const LoadingRect& r : LoadingScreenMotion( m_Layout, settings, fraction, ms ) )
            list.AddRectFilled(
                 { static_cast<float>( r.X ) * sx, static_cast<float>( r.Y ) * sy },
                 { static_cast<float>( r.X + r.Width ) * sx, static_cast<float>( r.Y + r.Height ) * sy }, accent );
    }

    void LoadingScreenPainter::Release()
    {
        m_Texture.reset();
        m_Revision = 0;
    }
} // namespace Desert::UI
