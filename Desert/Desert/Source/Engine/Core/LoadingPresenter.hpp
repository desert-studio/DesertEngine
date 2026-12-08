#pragma once

// LOADING-GAP-3 contract. Committed before any package starts; edited by none.
//
// THE LOADING PRESENTER (C++ pattern: active object owning one resource on its own thread; the UE MoviePlayer
// loading-thread role). Once the swap chain exists the Application hands the screen from the platform cover
// (BootCover) to this presenter. While it is held, it alone acquires and presents swap chain images, every
// kLoadingPresentPeriodMs, from its own thread: it uploads the newest picture, draws the motion (bar, spinner,
// stage) and runs the one display-encode program. The main thread may stall for seconds; the screen does not.
//
// RULES
// - While held, no other code acquires or presents a swap chain image. A world frame recorded under
//   HoldMode::WorldFrames is submitted without an image (VulkanRenderer submits a frame that holds none).
// - Under HoldMode::SkipFrames Application::Run skips the frame and calls Layer::OnCoverTick (the BootCover rule).
// - A swap chain rebuild requested while held is applied by the presenter thread, never by the frame loop.
// - Queue access goes through VulkanDevice::LockQueues(), as for every submit and present.
// - Release() returns after the presenter's last present completed and its images are back; the caller's next
//   acquire is the first one of the game.

#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace Desert::Graphic
{
    class SwapChain;
} // namespace Desert::Graphic

namespace Desert::Engine
{
    class Device;
} // namespace Desert::Engine

namespace Desert::Core
{
    inline constexpr double kLoadingPresentPeriodMs = 16.0; ///< the presenter's present period

    enum class LoadingHoldMode : uint8_t
    {
        SkipFrames,  ///< boot before the first layer frame: Application::Run skips frames, calls OnCoverTick
        WorldFrames, ///< boot warm-up and travel: world frames run and are submitted without a swap chain image
    };

    class LoadingPresenter
    {
    public:
        virtual ~LoadingPresenter() = default;

        /// The picture to show (any thread); the presenter takes the newest on its next present.
        virtual void SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture ) = 0;
        /// The bar fraction and the stage line the motion is drawn from (any thread).
        virtual void SetProgress( float fraction, std::string stage ) = 0;

        /// Main thread: starts presenting (or changes the mode of a running hold). Idempotent per mode.
        virtual void Hold( LoadingHoldMode mode ) = 0;
        /// Main thread: stops presenting; returns once the last present completed. Idempotent.
        virtual void Release() = 0;
        [[nodiscard]] virtual bool            IsHeld() const = 0;
        [[nodiscard]] virtual LoadingHoldMode Mode() const   = 0;

        /// The longest interval between two completed presents since the last ResetGap, and the stage line
        /// shown when it ended. Any thread.
        [[nodiscard]] virtual double      LongestPresentGapMs() const = 0;
        [[nodiscard]] virtual std::string LongestPresentGapAt() const = 0;
        /// Main thread: starts a new gap window (a travel starts one).
        virtual void ResetGap() = 0;

        /// Any thread: the next completed present is read back and written to @p path as PNG on a JobSystem
        /// worker. The returned value is the write's result, ready once the file is closed.
        [[nodiscard]] virtual std::shared_ptr<const Common::BoolResultStr>
        CaptureNextPresent( std::filesystem::path path ) = 0;
        /// True while a capture asked by CaptureNextPresent has not been written yet.
        [[nodiscard]] virtual bool CapturePending() const = 0;
    };

    /// Builds the presenter for @p swapChain (Vulkan: VulkanLoadingPresenter). Main thread, after the swap chain
    /// was created; the presenter starts released.
    [[nodiscard]] Common::ResultStr<std::unique_ptr<LoadingPresenter>>
    CreateLoadingPresenter( const std::shared_ptr<Engine::Device>& device,
                            const std::shared_ptr<Graphic::SwapChain>& swapChain );

    /// The application's presenter; null before the swap chain exists. Main thread.
    [[nodiscard]] LoadingPresenter* ApplicationLoadingPresenter();
} // namespace Desert::Core
