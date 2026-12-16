#pragma once

// LOADING-SCREEN contract. Committed before any package starts; edited by none.
//
// THE PLATFORM COVER (UE FWindowsPlatformSplash, but showing the game's authored screen, not a fixed bitmap). The
// Application owns it from window creation until a layer releases it. The Window paints it (GDI / Cocoa) on the
// main thread, and the keep-alive repaints its motion every kBootCoverPeriodMs, so the window never stops
// repainting while the main thread is busy in a slice.
//
// RULE: nothing is presented through Vulkan while the cover is held. Application::Run skips the frame (as for a
// zero drawable area) and calls Layer::OnCoverTick instead. The Runtime releases the cover in the same tick it
// presents its first authored loading frame, so the first Vulkan present IS the loading screen.

#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <memory>
#include <string>

namespace Desert::Core
{
    inline constexpr double kBootCoverPeriodMs = 16.0; ///< the cover's motion repaint period

    class BootCover
    {
    public:
        virtual ~BootCover() = default;

        /// The picture to show (any thread); the painter takes the newest on its next paint.
        virtual void SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture ) = 0;
        /// The bar fraction the motion is drawn from (any thread).
        virtual void SetProgress( float fraction ) = 0;
        /// True while the cover is held (no Vulkan present happens).
        [[nodiscard]] virtual bool IsHeld() const = 0;
        /// Main thread: ends the cover; the next present is the caller's. Idempotent.
        virtual void Release() = 0;
        /// ms since process start of the first cover paint that showed an authored picture; 0 = none yet.
        [[nodiscard]] virtual double FirstPictureMs() const = 0;
        /// The longest interval between two completed paints (cover paints, then presents) and its step label.
        [[nodiscard]] virtual double      LongestPaintGapMs() const = 0;
        [[nodiscard]] virtual std::string LongestPaintGapAt() const = 0;
    };

    /// The application's cover; null once released. Main thread.
    [[nodiscard]] BootCover* ApplicationBootCover();
} // namespace Desert::Core
