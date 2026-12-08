#pragma once

#include <Common/Core/KeyCodes.hpp>
#include <Common/Core/MouseButton.hpp>

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// THE KEYS AN INPUT MAPPING CONTEXT CAN NAME (GP1a) — UE's FKey, as far as this engine's devices go: a keyboard
// key, a mouse button, one of the mouse's relative axes, the mouse wheel, or a gamepad button / axis
// (NAMAQ-PAWN). A mapping states its key BY NAME in the asset ("W", "Space", "LeftMouseButton", "Mouse2D",
// "MouseWheel", "GamepadLeft2D"), so a file reads the same on every platform and a rename of an enumerator never
// silently rebinds a context. InputKeyFromName is the ONE parser of those names: the asset reader refuses a name
// it does not know, and the subsystem resolves names through it.
namespace Desert::Input
{
    /// A gamepad's buttons, in the layout of an Xbox pad (UE's Gamepad_FaceButton_Bottom = A / Cross).
    enum class GamepadButton : uint8_t
    {
        FaceBottom,
        FaceRight,
        FaceLeft,
        FaceTop,
        LeftShoulder,
        RightShoulder,
        Back,
        Start,
        LeftStickPress,
        RightStickPress,
        DPadUp,
        DPadRight,
        DPadDown,
        DPadLeft,
        Count,
    };
    inline constexpr std::size_t kGamepadButtonCount = static_cast<std::size_t>( GamepadButton::Count );

    /// A gamepad's analog inputs: a stick is one 2D value, a trigger one 1D value.
    enum class GamepadAxis : uint8_t
    {
        LeftStick,
        RightStick,
        LeftTrigger,
        RightTrigger,
    };

    /// One reading of the first connected gamepad (all zero when none is connected: nothing is held). Sticks
    /// are -1..1 with X right and Y UP positive (UE's Gamepad_LeftY), triggers 0..1.
    struct GamepadState
    {
        std::array<bool, kGamepadButtonCount> Buttons{};
        glm::vec2                             LeftStick{ 0.0f };
        glm::vec2                             RightStick{ 0.0f };
        float                                 LeftTrigger  = 0.0f;
        float                                 RightTrigger = 0.0f;
    };

    struct InputKey
    {
        enum class Device : uint8_t
        {
            Keyboard,      // Code is a Common::KeyCode
            MouseButton,   // Code is a Common::MouseButton
            MouseX,        // relative cursor motion this frame, X (pixels)
            MouseY,        // relative cursor motion this frame, Y (pixels)
            Mouse2D,       // both, as one 2D value (UE's Mouse XY 2D-Axis)
            MouseWheel,    // wheel notches this frame, positive turned away from the user (UE's MouseWheelAxis)
            GamepadButton, // Code is a GamepadButton
            GamepadAxis,   // Code is a GamepadAxis
        };

        Device   Kind = Device::Keyboard;
        uint16_t Code = 0;

        [[nodiscard]] bool operator==( const InputKey& ) const = default;

        [[nodiscard]] static constexpr InputKey Of( const Common::KeyCode code )
        {
            return { Device::Keyboard, static_cast<uint16_t>( code ) };
        }
        [[nodiscard]] static constexpr InputKey Of( const Common::MouseButton button )
        {
            return { Device::MouseButton, static_cast<uint16_t>( button ) };
        }
        [[nodiscard]] static constexpr InputKey Of( const GamepadButton button )
        {
            return { Device::GamepadButton, static_cast<uint16_t>( button ) };
        }
        [[nodiscard]] static constexpr InputKey Of( const GamepadAxis axis )
        {
            return { Device::GamepadAxis, static_cast<uint16_t>( axis ) };
        }
    };

    /// The key a mapping's name states: "A".."Z", "0".."9", Space, Enter, Escape, Tab, Backspace, Up, Down,
    /// Left, Right, F1..F12, Left/Right Shift/Control/Alt, Left/Right/MiddleMouseButton, MouseX, MouseY,
    /// Mouse2D, MouseWheel, GamepadLeft2D, GamepadRight2D, GamepadLeft/RightTrigger, GamepadFaceBottom/Right/
    /// Left/Top, GamepadLeft/RightShoulder, GamepadBack, GamepadStart, GamepadLeft/RightStickPress,
    /// GamepadDPadUp/Right/Down/Left. Anything else is nullopt — never a default key.
    std::optional<InputKey> InputKeyFromName( std::string_view name );

    /// Every name InputKeyFromName accepts, each once (letters, digits, F1..F12, then the named keys): the
    /// editor's key picker lists exactly what a mapping may state.
    [[nodiscard]] std::vector<std::string> InputKeyNames();

    /**
     * @brief One frame of raw device state, as the platform layer sampled it — the subsystem's only input.
     *
     * The subsystem never reads a device itself: a frame is data, so a scripted sequence of frames is the
     * same evaluation the game runs (the triggers are tested that way).
     */
    struct RawInputFrame
    {
        std::vector<Common::KeyCode>     KeysDown;
        std::vector<Common::MouseButton> MouseButtonsDown;
        glm::vec2                        MouseDelta{ 0.0f };
        float                            WheelDelta = 0.0f; ///< wheel notches this frame
        GamepadState                     Gamepad;
    };

    /// The raw value @p key has in @p frame, before any modifier: 1 or 0 in X for a key or button (a gamepad
    /// button too), the delta in X for MouseX/MouseY, (dx, dy) for Mouse2D, the notches in X for MouseWheel,
    /// (x, y) for a gamepad stick, 0..1 in X for a trigger.
    glm::vec3 RawKeyValue( const InputKey& key, const RawInputFrame& frame );
} // namespace Desert::Input
