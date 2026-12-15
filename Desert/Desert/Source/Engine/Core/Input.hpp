#pragma once

#include <utility>

#include <Common/Core/KeyCodes.hpp>
#include <Common/Core/MouseButton.hpp>

#include <glm/vec2.hpp>

struct GLFWwindow;

namespace Desert::Input
{
    struct GamepadState; // Engine/Input/InputKey.hpp

    enum class MouseState
    {
        Visible,
        Hidden,
        Locked
    };

    /// The pointer travel the window reported since the last Mouse::TakeMotion (NAMAQ-PAWN).
    struct PointerMotion
    {
        glm::vec2 Delta{ 0.0f }; ///< cursor travel, pixels (X right, Y down)
        float     Wheel = 0.0f;  ///< wheel notches, positive turned away from the user
    };

    class Mouse
    {
    public:
        explicit Mouse();

        static Mouse& Get();

        bool                    IsMouseButtonPressed( Common::MouseButton button );
        float                   GetMouseX();
        float                   GetMouseY();
        std::pair<float, float> GetMousePosition();

        /// A mode change resets the cursor baseline: the travel GLFW reports across a lock (the recentre, the
        /// restore) is not motion, so the first cursor event after it only sets where the next one starts.
        void SetCursorMode( MouseState mode );

        MouseState GetVisibility() const
        {
            return m_MouseMode;
        }

        /// The cursor travel and wheel notches the window's cursor-position and scroll EVENTS carried since the
        /// last call, and starts the next window. Events, never a polled position: a cursor event a control
        /// channel replays through the window's callbacks turns the view exactly as a hand on the mouse does.
        [[nodiscard]] PointerMotion TakeMotion();

    private:
        using CursorPosCallback = void ( * )( GLFWwindow*, double, double );
        using ScrollCallback    = void ( * )( GLFWwindow*, double, double );

        // Installed on the window by the constructor, each calling the callback it replaced first (the UI
        // layer's, the window's), so nothing that listened before stops hearing the events.
        static void OnCursorPos( GLFWwindow* window, double x, double y );
        static void OnScroll( GLFWwindow* window, double xOffset, double yOffset );

        MouseState        m_MouseMode = MouseState::Visible;
        const void*       m_Window    = nullptr;
        CursorPosCallback m_PreviousCursorPos = nullptr;
        ScrollCallback    m_PreviousScroll    = nullptr;
        PointerMotion     m_Motion;
        glm::vec2         m_CursorBaseline{ 0.0f };
        bool              m_HasCursorBaseline = false;
    };

    class Keyboard
    {
    public:
        static bool IsKeyPressed( Common::KeyCode keycode );
    };

    class Gamepad
    {
    public:
        /// The first connected joystick GLFW knows a gamepad mapping for, read now; all zero when none is.
        [[nodiscard]] static GamepadState Sample();
    };
} // namespace Desert::Input