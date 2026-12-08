#include <Engine/Core/Input.hpp>
#include <Engine/Core/EngineContext.hpp>

#include <Engine/Core/Glfw.hpp>
#include <Engine/Input/InputKey.hpp>

#include <array>
#include <cstddef>
#include <utility>

namespace Desert::Input
{
    bool Keyboard::IsKeyPressed( Common::KeyCode key )
    {
        auto state = glfwGetKey( static_cast<GLFWwindow*>( EngineContext::GetInstance().GetNativeWindowHandle() ),
                                 static_cast<int>( key ) );
        return state == GLFW_PRESS || state == GLFW_REPEAT;
    }

    Mouse::Mouse() : m_Window( EngineContext::GetInstance().GetNativeWindowHandle() )
    {
        auto* window        = static_cast<GLFWwindow*>( const_cast<void*>( m_Window ) );
        m_PreviousCursorPos = glfwSetCursorPosCallback( window, &Mouse::OnCursorPos );
        m_PreviousScroll    = glfwSetScrollCallback( window, &Mouse::OnScroll );
    }

    void Mouse::OnCursorPos( GLFWwindow* window, const double x, const double y )
    {
        Mouse& mouse = Get();
        if ( mouse.m_PreviousCursorPos != nullptr )
            mouse.m_PreviousCursorPos( window, x, y );
        const glm::vec2 position( static_cast<float>( x ), static_cast<float>( y ) );
        if ( mouse.m_HasCursorBaseline )
            mouse.m_Motion.Delta += position - mouse.m_CursorBaseline;
        mouse.m_CursorBaseline    = position;
        mouse.m_HasCursorBaseline = true;
    }

    // xOffset is a horizontal wheel (a tilt wheel, a touchpad's sideways swipe): no InputKey names that device.
    void Mouse::OnScroll( GLFWwindow* window, const double xOffset, const double yOffset )
    {
        Mouse& mouse = Get();
        if ( mouse.m_PreviousScroll != nullptr )
            mouse.m_PreviousScroll( window, xOffset, yOffset );
        mouse.m_Motion.Wheel += static_cast<float>( yOffset );
    }

    PointerMotion Mouse::TakeMotion()
    {
        return std::exchange( m_Motion, PointerMotion{} );
    }

    bool Mouse::IsMouseButtonPressed( Common::MouseButton button )
    {
        auto state = glfwGetMouseButton( static_cast<GLFWwindow*>( const_cast<void*>( m_Window ) ), static_cast<int32_t>( button ) );

        return state == GLFW_PRESS;
    }

    float Mouse::GetMouseX()
    {
        auto [x, y] = GetMousePosition();
        return (float)x;
    }

    float Mouse::GetMouseY()
    {
        auto [x, y] = GetMousePosition();
        return (float)y;
    }

    std::pair<float, float> Mouse::GetMousePosition()
    {
        double x, y;
        glfwGetCursorPos( static_cast<GLFWwindow*>( const_cast<void*>( m_Window ) ), &x, &y );
        return { (float)x, (float)y };
    }

    Mouse& Mouse::Get()
    {
        static Mouse s_Instance;
        return s_Instance;
    }

    void Mouse::SetCursorMode( MouseState mode )
    {
        m_MouseMode         = mode;
        m_HasCursorBaseline = false;
        m_Motion.Delta      = glm::vec2( 0.0f );

        glfwSetInputMode( static_cast<GLFWwindow*>( const_cast<void*>( m_Window ) ), GLFW_CURSOR, GLFW_CURSOR_NORMAL + (int)mode );
    }

    GamepadState Gamepad::Sample()
    {
        GamepadState state;
        for ( int joystick = GLFW_JOYSTICK_1; joystick <= GLFW_JOYSTICK_LAST; ++joystick )
        {
            GLFWgamepadstate pad;
            if ( !glfwJoystickIsGamepad( joystick ) || glfwGetGamepadState( joystick, &pad ) != GLFW_TRUE )
                continue;
            // GamepadButton's order, as GLFW numbers the same buttons (GUIDE is the system's, never a mapping's).
            static constexpr std::array<int, kGamepadButtonCount> kGlfwButton = {
                 GLFW_GAMEPAD_BUTTON_A,           GLFW_GAMEPAD_BUTTON_B,           GLFW_GAMEPAD_BUTTON_X,
                 GLFW_GAMEPAD_BUTTON_Y,           GLFW_GAMEPAD_BUTTON_LEFT_BUMPER, GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER,
                 GLFW_GAMEPAD_BUTTON_BACK,        GLFW_GAMEPAD_BUTTON_START,       GLFW_GAMEPAD_BUTTON_LEFT_THUMB,
                 GLFW_GAMEPAD_BUTTON_RIGHT_THUMB, GLFW_GAMEPAD_BUTTON_DPAD_UP,     GLFW_GAMEPAD_BUTTON_DPAD_RIGHT,
                 GLFW_GAMEPAD_BUTTON_DPAD_DOWN,   GLFW_GAMEPAD_BUTTON_DPAD_LEFT,
            };
            for ( std::size_t i = 0; i < kGamepadButtonCount; ++i )
                state.Buttons[i] = pad.buttons[kGlfwButton[i]] == GLFW_PRESS;
            // GLFW's stick Y is down-positive and its triggers rest at -1: Y is flipped to up-positive and the
            // triggers mapped onto 0..1.
            state.LeftStick  = { pad.axes[GLFW_GAMEPAD_AXIS_LEFT_X], -pad.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] };
            state.RightStick = { pad.axes[GLFW_GAMEPAD_AXIS_RIGHT_X], -pad.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] };
            state.LeftTrigger  = 0.5f * ( pad.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] + 1.0f );
            state.RightTrigger = 0.5f * ( pad.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] + 1.0f );
            return state;
        }
        return state;
    }

} // namespace Desert::Input
