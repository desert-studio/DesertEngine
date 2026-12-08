#pragma once

// LoadingScreenPainter - the Render2D painter of a composed loading screen (the Vulkan side of the one
// picture the platform cover also shows). The picture is one sRGB texture drawn full screen; the moving part
// (bar fill or spinner dots) is LoadingScreenMotion's rects in the Accent colour, so cover and Vulkan show the
// same pixels and the hand-off between them has no jump.

#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <memory>

namespace Desert::Graphic
{
    class Image2D;
}
namespace Desert::Graphic::Render2D
{
    class DrawList2D;
}

namespace Desert::UI
{
    class LoadingScreenPainter
    {
    public:
        /// Main thread, outside the frame's recording: creates the texture of @p picture when its Revision is
        /// new. The error names the size; the previous texture stays.
        [[nodiscard]] Common::BoolResultStr Upload( const LoadingScreenPicture& picture );

        [[nodiscard]] bool HasPicture() const
        {
            return m_Texture != nullptr;
        }

        /// The picture over the whole @p width x @p height surface, then the motion at @p fraction / @p ms, all
        /// at @p alpha (the FadeOut into the first game frame).
        void Draw( Graphic::Render2D::DrawList2D& list, float width, float height,
                   const Project::LoadingScreenSettings& settings, float fraction, double ms, float alpha ) const;

        /// Drops the texture (the first game frame is past the fade).
        void Release();

    private:
        std::shared_ptr<Graphic::Image2D> m_Texture;
        LoadingScreenLayout               m_Layout;
        uint32_t                          m_Width = 0, m_Height = 0;
        uint64_t                          m_Revision = 0;
    };
} // namespace Desert::UI
