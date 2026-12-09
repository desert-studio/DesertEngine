#pragma once
//
// THE ESC QUALITY MENU of the game window (UE: a game's graphics options page, UGameUserSettings::ApplySettings).
// Esc opens it over the running level; Up/Down pick a row, Left/Right change its value, Esc closes. Every change
// goes through Common::Scalability::QualityState at once (no restart): RuntimeLayer pushes
// QualityState::Resolved() to the renderer each frame, so the next frame already runs the new method. While it is
// closed a one-line corner label names the anti-aliasing that is actually running, so a recorded video says which
// mode it shows.
//
// Owned by RuntimeLayer (one per game window); drawn into the window's 2D list after the level's UI.

#include <Common/Core/Entt.hpp>
#include <Common/Core/KeyCodes.hpp>
#include <Common/Settings/Scalability.hpp>
#include <Render2DCore/DrawList2D.hpp>

#include <string>

namespace Desert::Player
{
    class QualityMenu
    {
    public:
        // A key press of the game window. Returns true when the menu took it (Esc always; every key while open):
        // the caller then keeps it from the player. @p scene: the level's registry (the Wind row switches its
        // ECS::WindSwitch), null while no level is loaded.
        bool OnKeyPressed( Common::KeyCode key, entt::registry* scene );

        [[nodiscard]] bool IsOpen() const noexcept
        {
            return m_Open;
        }

        // The panel while open, the corner label while closed. @p width, @p height: the window in pixels.
        void Draw( Graphic::Render2D::DrawList2D& dl, float width, float height, const entt::registry* scene ) const;

    private:
        enum class Row : int
        {
            AntiAliasing = 0,
            TsrHistory,
            RenderScale,
            Wind,
            Overall,
            Recommended,
            Count
        };

        void                      Step( int direction, entt::registry* scene );
        void                      Report( const Common::Scalability::QualityState::ApplyReport& report );
        [[nodiscard]] std::string RowText( Row row, const entt::registry* scene ) const;

        bool        m_Open = false;
        int         m_Row  = 0;
        std::string m_Status; // the last change's fallback or refusal; empty when it ran as asked
    };
} // namespace Desert::Player
