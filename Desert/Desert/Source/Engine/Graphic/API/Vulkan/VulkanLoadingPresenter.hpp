#pragma once

// THE VULKAN LOADING PRESENTER (Core::LoadingPresenter; LOADING-GAP-3). An active object: one thread owns the swap
// chain's acquire and present while the presenter is held, and every other thread only posts state (the picture,
// the progress, hold / release) to it. A beat every Core::kLoadingPresentPeriodMs:
//   1. takes the newest picture and progress - or, while a movie is set and not Finished, the movie's picture
//      (LoadingMovie::Beat; the movie's sequence and decode run on this thread from then on);
//   2. uploads the picture through its staging buffer when its Revision changed;
//   3. acquires an image with its own semaphore;
//   4. blits the picture over the whole image and the motion rects (bar fill, spinner dots) over it - a movie
//      picture instead into the rect it fits, aspect kept, on a black clear (letterbox), with no motion;
//   5. submits and presents (both under VulkanLogicalDevice's queue lock), and tells the movie its picture is on
//      screen (LoadingMovie::NotifyPresented);
//   6. notes the present's time and the gap since the previous one ("movie" while the movie is on screen).
//
// THE DISPLAY ENCODE IS THE TRANSFER BLIT'S FORMAT CONVERSION, NOT A RASTER PASS. The picture is sRGB-encoded
// RGBA8 (LoadingScreenPicture::Rgba). Into an SDR UNORM back buffer (BGRA8, RGB10A2) its codes are copied: the
// picture image is R8G8B8A8_UNORM and the blit converts only the channel order and depth - SwapchainBlit's copy,
// with no dither to apply to a source that is already 8-bit. Into an sRGB back buffer and into the scRGB
// half-float one (HDR-OUTPUT) the picture image is R8G8B8A8_SRGB, and the blit decodes the transfer (IEC
// 61966-2-1) on the way: white lands on 1.0, scRGB paper white - DisplayEncodeScRGB's SrgbToLinearExtended for
// values in [0, 1]. A raster pass of those programs would need a pipeline and descriptor path owned by this thread
// beside the frame's RDG and MaterialExecutor (game-thread objects); the blit is the same transform with neither.
//
// Owned by the Application (Engine tier); destroyed before the swap chain. Its thread starts with it and idles
// while released.

#include <Engine/Core/LoadingPresenter.hpp>

#include <Common/Core/JobSystem.hpp>

#include <vulkan/vulkan.h>

#include <glm/vec4.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Desert::Graphic::API::Vulkan
{
    class VulkanLogicalDevice;
    class VulkanSwapChain;

    class VulkanLoadingPresenter final : public Core::LoadingPresenter
    {
    public:
        /// Main thread. Creates the command pool, two beat slots (command buffer, fence, acquire semaphore) and
        /// starts the thread, released. The error names the Vulkan object that failed.
        [[nodiscard]] static Common::ResultStr<std::unique_ptr<VulkanLoadingPresenter>>
        Create( std::shared_ptr<VulkanLogicalDevice> device, std::shared_ptr<VulkanSwapChain> swapChain,
                Common::JobSystem& jobs );

        ~VulkanLoadingPresenter() override;
        VulkanLoadingPresenter( const VulkanLoadingPresenter& )            = delete;
        VulkanLoadingPresenter& operator=( const VulkanLoadingPresenter& ) = delete;

        void SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture ) override;
        void SetProgress( float fraction, std::string stage ) override;
        /// Until an accent is posted the bar fill and the spinner are not drawn, and the first beat says so once.
        void SetAccent( const glm::vec4& linearAccent ) override;

        void               SetMovie( std::shared_ptr<Core::LoadingMovie> movie ) override;
        [[nodiscard]] bool MoviePlaying() const override;

        void                                Hold( Core::LoadingHoldMode mode ) override;
        void                                Release() override;
        [[nodiscard]] bool                  IsHeld() const override;
        [[nodiscard]] Core::LoadingHoldMode Mode() const override;

        [[nodiscard]] double      LongestPresentGapMs() const override;
        [[nodiscard]] std::string LongestPresentGapAt() const override;
        [[nodiscard]] double      LongestSlotWaitMs() const override;
        void                      ResetGap() override;

        [[nodiscard]] std::shared_ptr<const Common::BoolResultStr>
                           CaptureNextPresent( std::filesystem::path path ) override;
        [[nodiscard]] bool CapturePending() const override;

    private:
        using Clock = std::chrono::steady_clock;

        static constexpr uint32_t kSlots = 2; ///< beats in flight: one recording while the other's GPU work runs

        struct Slot
        {
            VkCommandBuffer Commands      = VK_NULL_HANDLE;
            VkFence         Done          = VK_NULL_HANDLE; ///< created unsignalled; reset right before a submit
            VkSemaphore     ImageAcquired = VK_NULL_HANDLE;
            bool            Submitted     = false; ///< Done belongs to a submit nobody waited yet
        };

        /// A capture asked for and not yet carried by a present.
        struct CaptureRequest
        {
            std::filesystem::path                  Path;
            std::shared_ptr<Common::BoolResultStr> Result;
        };

        /// Captures in flight (asked, recorded or being written), shared with the writing workers, which may
        /// outlive a beat; the destructor waits it empty.
        struct CaptureTracker
        {
            std::mutex              Mutex;
            std::condition_variable Done;
            uint32_t                InFlight = 0; ///< under Mutex
            std::atomic<uint32_t>   Pending{ 0 }; ///< InFlight, readable without the lock

            void Begin();
            void Finish( Common::BoolResultStr& into, Common::BoolResultStr outcome );
            void WaitAll();
        };

        /// The picture as uploaded, and the images it lives in while held.
        struct PictureImages
        {
            VkImage  Picture           = VK_NULL_HANDLE;
            void*    PictureAllocation = nullptr;        // VmaAllocation
            VkImage  Accent            = VK_NULL_HANDLE; ///< 1x1, the motion's colour
            void*    AccentAllocation  = nullptr;
            VkBuffer Staging           = VK_NULL_HANDLE; ///< picture bytes, then the accent texel
            void*    StagingAllocation = nullptr;
            VkFormat Format            = VK_FORMAT_UNDEFINED;
            uint32_t Width = 0, Height = 0;
            uint64_t Revision       = 0;     ///< of the picture last uploaded; 0 = none
            bool     Movie          = false; ///< the picture last uploaded is the movie's (its own revisions)
            std::optional<std::array<uint8_t, 4>> AccentTexel; ///< the accent texel's bytes as uploaded
            bool     Initialized    = false; ///< both images are in TRANSFER_SRC
        };

        VulkanLoadingPresenter( std::shared_ptr<VulkanLogicalDevice> device,
                                std::shared_ptr<VulkanSwapChain> swapChain, Common::JobSystem& jobs );

        [[nodiscard]] Common::BoolResultStr CreateSlots();
        void                                DestroySlots();

        /// The thread's body: idles while released, beats while held, finishes a hold on Release.
        void Run() noexcept;
        /// One present. Failures are logged once per kind; the gap measures them.
        void Beat();
        /// After the last beat of a hold: waits the slots, frees the picture images, gives the swap chain back.
        void FinishHold();

        void                                WaitSlots();
        [[nodiscard]] Common::BoolResultStr EnsurePictureImages( const UI::LoadingScreenPicture& picture );
        void                                FreePictureImages();
        [[nodiscard]] Common::BoolResultStr WriteStaging( const UI::LoadingScreenPicture& picture,
                                                          const std::array<uint8_t, 4>&   accent );
        /// @p letterbox: the picture keeps its aspect inside the image, on black (the movie); otherwise it covers
        /// the whole image.
        [[nodiscard]] Common::BoolResultStr RecordBeat( const Slot& slot, uint32_t imageIndex,
                                                        const UI::LoadingScreenPicture& picture, bool upload,
                                                        bool letterbox, const std::vector<UI::LoadingRect>& motion,
                                                        VkBuffer captureBuffer );
        void NotePresent( Clock::time_point at, const std::string& stage );
        /// Presenter thread: one wait for a slot's fence, measured around vkWaitForFences.
        void NoteSlotWait( Clock::duration waited );
        /// Fences the presented beat's copy and posts its read, pack and PNG write to a worker.
        void PostCapture( VkBuffer buffer, void* allocation, std::vector<CaptureRequest> requests );
        void FailCaptures( std::vector<CaptureRequest>& requests, const std::string& reason );
        void LogOnce( uint32_t kind, const std::string& message );
        /// Presenter thread: a beat that cannot present for a lasting reason lets the movie go (logged once with
        /// @p why), so MoviePlaying() turns false and the load's reveal does not wait on a picture never shown.
        void DropMovie( const std::string& why );

        const std::shared_ptr<VulkanLogicalDevice> m_Device;
        const std::shared_ptr<VulkanSwapChain>     m_SwapChain;
        Common::JobSystem&                         m_Jobs;
        const Clock::time_point                    m_Created = Clock::now();

        VkCommandPool                   m_CommandPool = VK_NULL_HANDLE;
        std::array<Slot, kSlots>        m_Slots{};
        std::vector<VkSemaphore>        m_RenderComplete; ///< one per swap chain image (index = image index)
        uint64_t                        m_Beat = 0;       ///< presenter thread only
        PictureImages                   m_Images;         ///< presenter thread only
        std::shared_ptr<CaptureTracker> m_Captures    = std::make_shared<CaptureTracker>();
        uint32_t                        m_LoggedKinds = 0; ///< presenter thread only: LogOnce's bits
        /// Presenter thread only: a submit failed after its acquire, so a slot's semaphore is left signalled
        /// and its image unpresented; no beat runs again (logged once; the device is lost in every case seen).
        bool m_Broken = false;

        // Posted state (any thread).
        mutable std::mutex                              m_StateMutex;
        std::shared_ptr<const UI::LoadingScreenPicture> m_Picture;
        float                                           m_Fraction = 0.0f;
        std::string                                     m_Stage;
        std::optional<glm::vec4>                        m_Accent;
        std::shared_ptr<Core::LoadingMovie>             m_Movie; ///< dropped once Finished, on Release, by DropMovie
        std::vector<CaptureRequest>                     m_CaptureRequests;

        // Hold / release (main thread) against the thread.
        mutable std::mutex                 m_ControlMutex;
        std::condition_variable            m_Control;
        bool                               m_HoldRequested = false; ///< under m_ControlMutex
        bool                               m_Holding       = false; ///< under m_ControlMutex: until FinishHold ran
        bool                               m_Stop          = false; ///< under m_ControlMutex
        std::atomic<bool>                  m_Held{ false };
        std::atomic<Core::LoadingHoldMode> m_Mode{ Core::LoadingHoldMode::SkipFrames };

        // Present-gap and slot-wait statistics (any thread reads).
        mutable std::mutex               m_GapMutex;
        std::optional<Clock::time_point> m_LastPresent; ///< under m_GapMutex; the hold's start before its first
        double                           m_LongestGapMs = 0.0;
        std::string                      m_LongestGapAt;
        double                           m_LongestSlotWaitMs = 0.0; ///< under m_GapMutex

        std::thread m_Thread; // declared last: started once everything above exists
    };
} // namespace Desert::Graphic::API::Vulkan
