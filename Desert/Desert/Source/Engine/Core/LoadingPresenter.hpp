#pragma once

// LOADING-GAP-3 contract, extended by LOAD-POPIN (the movie) and LOAD-ROOT (the accent, the slot wait). Committed
// before any package starts; edited by none.
//
// THE LOADING PRESENTER (C++ pattern: active object owning one resource on its own thread; the UE MoviePlayer
// loading-thread role). Once the swap chain exists the Application hands the screen from the platform cover
// (BootCover) to this presenter. While it is held, it alone acquires and presents swap chain images, every
// kLoadingPresentPeriodMs, from its own thread: it uploads the newest picture, draws the motion (bar, spinner,
// stage) and encodes for the display with the blit itself. It owns no shader program and no pipeline: it presents
// before the first program of the boot exists. The main thread may stall for seconds; the screen does not.
//
// LOAD-POPIN: THE MOVIE IS THE PRESENTER'S. A movie set with SetMovie is asked for its picture every present
// (LoadingMovie::Beat) and drawn letterboxed on black, without the bar and the stage line, until it is Finished();
// from then on the presenter shows the loading picture with its motion again. The movie plays only while the
// presenter is held: a Release() with a movie still playing ends it (LoadingMovie::RequestSkip is not called;
// the host decides the reveal, see RuntimeLayer). A world frame never draws a movie.
//
// LOAD-ROOT: THE ACCENT IS THE HOST'S TO POST. The motion's colour is content (Project::LoadingScreenSettings::
// Accent); the host that posts the picture posts the accent with it. Until an accent is posted the bar fill and the
// spinner are not drawn and the first beat that needed it logs an error once.
//
// RULES
// - While held, no other code acquires or presents a swap chain image. A world frame recorded under
//   HoldMode::WorldFrames is submitted without an image (VulkanRenderer submits a frame that holds none).
// - Under HoldMode::SkipFrames Application::Run skips the frame and calls Layer::OnCoverTick (the BootCover rule).
// - A swap chain rebuild requested while held is applied by the presenter thread, never by the frame loop; the
//   movie's picture is fit to the new extent by the presenter's blit (the movie is not re-created).
// - Queue access goes through VulkanDevice::LockQueues(), as for every submit and present.
// - Release() returns after the presenter's last present completed and its images are back; the caller's next
//   acquire is the first one of the game.

#include <Engine/Core/LoadingMovie.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Common/Core/ResultStr.hpp>

#include <glm/vec4.hpp>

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
        /// The motion's colour, linear sRGB, as Project::LoadingScreenSettings::Accent (any thread); the presenter
        /// takes the newest on its next present. Posted by the host together with its first picture.
        virtual void SetAccent( const glm::vec4& linearAccent ) = 0;

        /// Main thread: the movie to play while held, from the next present on; null removes it. The presenter
        /// holds a reference until the movie is Finished() or removed.
        virtual void SetMovie( std::shared_ptr<LoadingMovie> movie ) = 0;
        /// Any thread: true while a set movie is not Finished() (what is on screen is the movie).
        [[nodiscard]] virtual bool MoviePlaying() const = 0;

        /// Main thread: starts presenting (or changes the mode of a running hold). Idempotent per mode.
        virtual void Hold( LoadingHoldMode mode ) = 0;
        /// Main thread: stops presenting; returns once the last present completed. Idempotent.
        virtual void Release() = 0;
        [[nodiscard]] virtual bool            IsHeld() const = 0;
        [[nodiscard]] virtual LoadingHoldMode Mode() const   = 0;

        /// The longest interval between two completed presents since the last ResetGap, and the stage line
        /// shown when it ended ("movie" while the movie was on screen). Any thread.
        [[nodiscard]] virtual double      LongestPresentGapMs() const = 0;
        [[nodiscard]] virtual std::string LongestPresentGapAt() const = 0;
        /// The longest single wait of the presenter thread for its own frame slot (the fence of the present it
        /// submitted before) since the last ResetGap. Any thread. A present gap that is a slot wait was spent in
        /// the GPU or its queue, not on the presenter thread: the two numbers are read side by side.
        [[nodiscard]] virtual double LongestSlotWaitMs() const = 0;
        /// Main thread: starts a new gap window, for the present gap and the slot wait (a travel starts one).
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
