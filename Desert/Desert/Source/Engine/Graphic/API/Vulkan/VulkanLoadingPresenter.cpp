#include <Engine/Graphic/API/Vulkan/VulkanLoadingPresenter.hpp>

#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanContext.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDevice.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanSwapChain.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Graphic/DeviceLost.hpp>
#include <Engine/Graphic/MappedMemory.hpp>
#include <Engine/Graphic/PixelPack.hpp>

#include <Common/Core/DevInstruments.hpp>
#include <Common/Core/EngineThread.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Profiler.hpp>

#include <Projects/LoadingScreenSettings.hpp>

#include <glm/common.hpp>
#include <glm/gtc/color_space.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <system_error>
#include <utility>

#if DESERT_DEV_INSTRUMENTS
// STB_IMAGE_WRITE_IMPLEMENTATION is compiled into stb_image.cpp; declarations only here.
#include <stb_image/stb_image_write.h>
#endif

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        // LogOnce's kinds: each failure is said once per presenter, the gap statistics measure the rest.
        enum LogKind : uint32_t
        {
            kLogAcquire   = 1u << 0,
            kLogSubmit    = 1u << 1,
            kLogPresent   = 1u << 2,
            kLogResources = 1u << 3,
            kLogRebuild   = 1u << 4,
            kLogAccent    = 1u << 5,
            kLogCapture   = 1u << 6,
            kLogFence     = 1u << 7,
            kLogMovie     = 1u << 8,
        };

        VulkanAllocator& Allocator()
        {
            return *SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                         ->GetVulkanAllocator();
        }

        /// The picture image's format for a back buffer of @p surface (the header's note: the blit IS the display
        /// encode). Refused for a surface whose encode the blit cannot express.
        Common::ResultStr<VkFormat> PictureFormatFor( const VkFormat surface )
        {
            switch ( surface )
            {
                case VK_FORMAT_B8G8R8A8_SRGB:
                case VK_FORMAT_R8G8B8A8_SRGB:
                case VK_FORMAT_R16G16B16A16_SFLOAT: // scRGB: the decode lands sRGB white on 1.0, paper white
                    return Common::MakeSuccess( VK_FORMAT_R8G8B8A8_SRGB );
                case VK_FORMAT_B8G8R8A8_UNORM:
                case VK_FORMAT_R8G8B8A8_UNORM:
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
                    return Common::MakeSuccess( VK_FORMAT_R8G8B8A8_UNORM ); // the codes, as SwapchainBlit copies
                default:
                    return Common::MakeFormattedError<VkFormat>(
                         "the loading presenter has no display encode for back buffer format {} (only the SDR "
                         "8-bit / 10-bit, sRGB and scRGB surfaces the swap chain picks)",
                         static_cast<int>( surface ) );
            }
        }

        constexpr VkImageSubresourceRange kColorRange{ .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                       .baseMipLevel   = 0,
                                                       .levelCount     = 1,
                                                       .baseArrayLayer = 0,
                                                       .layerCount     = 1 };

        VkImageBlit FullBlit( const uint32_t srcW, const uint32_t srcH, const VkOffset3D dst0,
                              const VkOffset3D dst1 )
        {
            VkImageBlit blit{};
            blit.srcSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 };
            blit.srcOffsets[0]  = { 0, 0, 0 };
            blit.srcOffsets[1]  = { static_cast<int32_t>( srcW ), static_cast<int32_t>( srcH ), 1 };
            blit.dstSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 };
            blit.dstOffsets[0]  = dst0;
            blit.dstOffsets[1]  = dst1;
            return blit;
        }
    } // namespace

    // ── CAPTURE TRACKER ─────────────────────────────────────────────────────────────────────────────────────────

    void VulkanLoadingPresenter::CaptureTracker::Begin()
    {
        const std::scoped_lock lock( Mutex );
        ++InFlight;
        Pending.store( InFlight, std::memory_order_release );
    }

    void VulkanLoadingPresenter::CaptureTracker::Finish( Common::BoolResultStr& into,
                                                         Common::BoolResultStr  outcome )
    {
        {
            const std::scoped_lock lock( Mutex );
            into = std::move( outcome ); // before the count falls: CapturePending() false means the value is final
            --InFlight;
            Pending.store( InFlight, std::memory_order_release );
        }
        Done.notify_all();
    }

    void VulkanLoadingPresenter::CaptureTracker::WaitAll()
    {
        std::unique_lock lock( Mutex );
        Done.wait( lock, [this]() { return InFlight == 0; } );
    }

    // ── LIFETIME ────────────────────────────────────────────────────────────────────────────────────────────────

    VulkanLoadingPresenter::VulkanLoadingPresenter( std::shared_ptr<VulkanLogicalDevice> device,
                                                    std::shared_ptr<VulkanSwapChain>     swapChain,
                                                    Common::JobSystem&                   jobs )
         : m_Device( std::move( device ) ), m_SwapChain( std::move( swapChain ) ), m_Jobs( jobs )
    {
    }

    Common::ResultStr<std::unique_ptr<VulkanLoadingPresenter>>
    VulkanLoadingPresenter::Create( std::shared_ptr<VulkanLogicalDevice> device,
                                    std::shared_ptr<VulkanSwapChain> swapChain, Common::JobSystem& jobs )
    {
        if ( !device || !swapChain )
            return Common::MakeFormattedError<std::unique_ptr<VulkanLoadingPresenter>>(
                 "the loading presenter needs the device and the swap chain (device {}, swap chain {})",
                 device ? "set" : "null", swapChain ? "set" : "null" );

        auto presenter = std::unique_ptr<VulkanLoadingPresenter>(
             new VulkanLoadingPresenter( std::move( device ), std::move( swapChain ), jobs ) );
        if ( const auto slots = presenter->CreateSlots(); !slots.IsSuccess() )
        {
            presenter->DestroySlots();
            return Common::MakeFormattedError<std::unique_ptr<VulkanLoadingPresenter>>(
                 "the loading presenter: {}", slots.GetError() );
        }
        VulkanLoadingPresenter* self = presenter.get();
        presenter->m_Thread = Common::StartEngineThread( "Loading Presenter", Common::ThreadPriority::AboveNormal,
                                                         [self]() noexcept { self->Run(); } );
        return Common::MakeSuccess( std::move( presenter ) );
    }

    Common::BoolResultStr VulkanLoadingPresenter::CreateSlots()
    {
        const VkDevice device = m_Device->GetVulkanLogicalDevice();

        const VkCommandPoolCreateInfo poolInfo{ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                                .queueFamilyIndex =
                                                     m_Device->GetPhysicalDevice()->GetGraphicsFamily() };
        if ( const VkResult res = vkCreateCommandPool( device, &poolInfo, nullptr, &m_CommandPool );
             res != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "vkCreateCommandPool: {}", VkResultToString( res ) );

        std::array<VkCommandBuffer, kSlots> commands{};
        const VkCommandBufferAllocateInfo   allocInfo{ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                       .commandPool        = m_CommandPool,
                                                       .level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                       .commandBufferCount = kSlots };
        if ( const VkResult res = vkAllocateCommandBuffers( device, &allocInfo, commands.data() );
             res != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "vkAllocateCommandBuffers: {}", VkResultToString( res ) );

        const VkFenceCreateInfo     fenceInfo{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        const VkSemaphoreCreateInfo semaphoreInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        for ( uint32_t i = 0; i < kSlots; ++i )
        {
            Slot& slot    = m_Slots[i];
            slot.Commands = commands[i];
            if ( const VkResult res = vkCreateFence( device, &fenceInfo, nullptr, &slot.Done ); res != VK_SUCCESS )
                return Common::MakeFormattedError<bool>( "vkCreateFence: {}", VkResultToString( res ) );
            if ( const VkResult res = vkCreateSemaphore( device, &semaphoreInfo, nullptr, &slot.ImageAcquired );
                 res != VK_SUCCESS )
                return Common::MakeFormattedError<bool>( "vkCreateSemaphore: {}", VkResultToString( res ) );
        }
        return BOOLSUCCESS;
    }

    void VulkanLoadingPresenter::DestroySlots()
    {
        const VkDevice device = m_Device->GetVulkanLogicalDevice();
        for ( Slot& slot : m_Slots )
        {
            if ( slot.Done != VK_NULL_HANDLE )
                vkDestroyFence( device, slot.Done, nullptr );
            if ( slot.ImageAcquired != VK_NULL_HANDLE )
                vkDestroySemaphore( device, slot.ImageAcquired, nullptr );
            slot = Slot{};
        }
        for ( VkSemaphore semaphore : m_RenderComplete )
            vkDestroySemaphore( device, semaphore, nullptr );
        m_RenderComplete.clear();
        if ( m_CommandPool != VK_NULL_HANDLE )
            vkDestroyCommandPool( device, m_CommandPool, nullptr ); // frees the command buffers with it
        m_CommandPool = VK_NULL_HANDLE;
    }

    VulkanLoadingPresenter::~VulkanLoadingPresenter()
    {
        Release();
        {
            const std::scoped_lock lock( m_ControlMutex );
            m_Stop = true;
        }
        m_Control.notify_all();
        if ( m_Thread.joinable() )
            m_Thread.join();

        // Asked and never carried by a present: answered now, so no caller waits on a presenter that is gone.
        std::vector<CaptureRequest> unanswered;
        {
            const std::scoped_lock lock( m_StateMutex );
            unanswered.swap( m_CaptureRequests );
        }
        FailCaptures( unanswered, "the loading presenter was destroyed before a present carried the capture" );
        m_Captures->WaitAll(); // the workers still writing read staging buffers of this device

        // A present waits a render-complete semaphore and no fence covers it: the device idles before they go.
        if ( m_Beat > 0 )
            m_Device->WaitIdle();
        DestroySlots();
    }

    // ── POSTED STATE ────────────────────────────────────────────────────────────────────────────────────────────

    void VulkanLoadingPresenter::SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture )
    {
        const std::scoped_lock lock( m_StateMutex );
        m_Picture = std::move( picture );
    }

    void VulkanLoadingPresenter::SetProgress( const float fraction, std::string stage )
    {
        const std::scoped_lock lock( m_StateMutex );
        m_Fraction = std::clamp( fraction, 0.0f, 1.0f );
        m_Stage    = std::move( stage );
    }

    void VulkanLoadingPresenter::SetAccent( const glm::vec4& linearAccent )
    {
        const std::scoped_lock lock( m_StateMutex );
        m_Accent = linearAccent;
    }

    void VulkanLoadingPresenter::SetMovie( std::shared_ptr<Core::LoadingMovie> movie )
    {
        const std::scoped_lock lock( m_StateMutex );
        m_Movie = std::move( movie );
    }

    bool VulkanLoadingPresenter::MoviePlaying() const
    {
        const std::scoped_lock lock( m_StateMutex );
        return m_Movie != nullptr && !m_Movie->Finished();
    }

    void VulkanLoadingPresenter::DropMovie( const std::string& why )
    {
        std::shared_ptr<Core::LoadingMovie> movie;
        {
            const std::scoped_lock lock( m_StateMutex );
            movie.swap( m_Movie );
        }
        if ( movie && !movie->Finished() )
            LogOnce( kLogMovie, std::format( "the startup movie is let go unfinished: {}", why ) );
    }

    // ── HOLD / RELEASE ──────────────────────────────────────────────────────────────────────────────────────────

    void VulkanLoadingPresenter::Hold( const Core::LoadingHoldMode mode )
    {
        m_Mode.store( mode, std::memory_order_release );
        {
            const std::scoped_lock lock( m_ControlMutex );
            if ( m_HoldRequested )
                return; // a running hold: only its mode changed
        }
        // Before the thread's first beat, and before the caller's next frame (Hold and Release are the main
        // thread's, so nothing starts a hold in between): from here no frame acquires and no frame boundary
        // rebuilds (VulkanSwapChainOutput).
        m_SwapChain->SetHeldByPresenter( true );
        {
            const std::scoped_lock lock( m_GapMutex );
            m_LastPresent = Clock::now(); // the wait for the first present is a gap like any other
        }
        m_Held.store( true, std::memory_order_release );
        {
            const std::scoped_lock lock( m_ControlMutex );
            m_HoldRequested = true;
            m_Holding       = true;
        }
        m_Control.notify_all();
    }

    void VulkanLoadingPresenter::Release()
    {
        {
            std::unique_lock lock( m_ControlMutex );
            if ( !m_HoldRequested && !m_Holding )
                return;
            m_HoldRequested = false;
            m_Control.notify_all();
            DESERT_PROFILE_WAIT( "LoadingPresenter: release" );
            // The thread finishes the beat it is in, waits its fences and hands the swap chain back (FinishHold).
            m_Control.wait( lock, [this]() { return !m_Holding; } );
        }
        m_Held.store( false, std::memory_order_release );
        // A movie still playing ends with the hold (the contract): the reference here goes, and with the host's
        // its player and its sound.
        std::shared_ptr<Core::LoadingMovie> movie;
        {
            const std::scoped_lock lock( m_StateMutex );
            movie.swap( m_Movie );
        }
    }

    bool VulkanLoadingPresenter::IsHeld() const
    {
        return m_Held.load( std::memory_order_acquire );
    }

    Core::LoadingHoldMode VulkanLoadingPresenter::Mode() const
    {
        return m_Mode.load( std::memory_order_acquire );
    }

    // ── GAP STATISTICS ──────────────────────────────────────────────────────────────────────────────────────────

    double VulkanLoadingPresenter::LongestPresentGapMs() const
    {
        const std::scoped_lock lock( m_GapMutex );
        return m_LongestGapMs;
    }

    std::string VulkanLoadingPresenter::LongestPresentGapAt() const
    {
        const std::scoped_lock lock( m_GapMutex );
        return m_LongestGapAt;
    }

    double VulkanLoadingPresenter::LongestSlotWaitMs() const
    {
        const std::scoped_lock lock( m_GapMutex );
        return m_LongestSlotWaitMs;
    }

    void VulkanLoadingPresenter::ResetGap()
    {
        const std::scoped_lock lock( m_GapMutex );
        m_LongestGapMs = 0.0;
        m_LongestGapAt.clear();
        m_LongestSlotWaitMs = 0.0;
        if ( m_Held.load( std::memory_order_acquire ) )
            m_LastPresent = Clock::now();
        else
            m_LastPresent.reset();
    }

    void VulkanLoadingPresenter::NotePresent( const Clock::time_point at, const std::string& stage )
    {
        const std::scoped_lock lock( m_GapMutex );
        if ( m_LastPresent )
        {
            const double gapMs = std::chrono::duration<double, std::milli>( at - *m_LastPresent ).count();
            if ( gapMs > m_LongestGapMs )
            {
                m_LongestGapMs = gapMs;
                m_LongestGapAt = stage;
            }
        }
        m_LastPresent = at;
    }

    void VulkanLoadingPresenter::NoteSlotWait( const Clock::duration waited )
    {
        const double           waitedMs = std::chrono::duration<double, std::milli>( waited ).count();
        const std::scoped_lock lock( m_GapMutex );
        m_LongestSlotWaitMs = std::max( m_LongestSlotWaitMs, waitedMs );
    }

    // ── CAPTURE ─────────────────────────────────────────────────────────────────────────────────────────────────

    std::shared_ptr<const Common::BoolResultStr>
    VulkanLoadingPresenter::CaptureNextPresent( std::filesystem::path path )
    {
#if DESERT_DEV_INSTRUMENTS
        auto result = std::make_shared<Common::BoolResultStr>(
             Common::MakeError( "the capture has not been written yet (CapturePending)" ) );
        m_Captures->Begin();
        {
            const std::scoped_lock lock( m_StateMutex );
            m_CaptureRequests.push_back( CaptureRequest{ .Path = std::move( path ), .Result = result } );
        }
        return result;
#else
        (void)path;
        return std::make_shared<Common::BoolResultStr>( Common::MakeError(
             "the loading presenter's capture is a development instrument (DESERT_DEV_INSTRUMENTS)" ) );
#endif
    }

    bool VulkanLoadingPresenter::CapturePending() const
    {
        return m_Captures->Pending.load( std::memory_order_acquire ) > 0;
    }

    void VulkanLoadingPresenter::FailCaptures( std::vector<CaptureRequest>& requests, const std::string& reason )
    {
        for ( CaptureRequest& request : requests )
            m_Captures->Finish( *request.Result,
                                Common::MakeFormattedError<bool>( "{}: {}", request.Path.string(), reason ) );
        requests.clear();
    }

    void VulkanLoadingPresenter::PostCapture( VkBuffer buffer, void* allocation,
                                              std::vector<CaptureRequest> requests )
    {
        const auto                       source = m_SwapChain->CapturePixelSource();
        VulkanSwapChain::CapturedStaging staging{ .Buffer     = buffer,
                                                  .Allocation = allocation,
                                                  .Width      = m_SwapChain->GetWidth(),
                                                  .Height     = m_SwapChain->GetHeight(),
                                                  .Source     = source.IsSuccess() ? source.GetValue()
                                                                                   : Graphic::PackedPixelSource{},
                                                  .Device     = m_Device->GetVulkanLogicalDevice() };

        // The copy rode the beat's submit; an empty submit after it signals once it (and the present's image
        // transition) landed - the same fence-after pattern as the frame capture's detach.
        const VkFenceCreateInfo fenceInfo{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if ( const VkResult res = vkCreateFence( staging.Device, &fenceInfo, nullptr, &staging.Ready );
             res != VK_SUCCESS )
        {
            staging.Ready = VK_NULL_HANDLE;
            WaitSlots(); // without a fence of its own, the beat's fence is the copy's
        }
        else if ( const VkResult submitted =
                       m_Device->SubmitToQueue( m_Device->GetGraphicsQueue(), 0, nullptr, staging.Ready );
                  submitted != VK_SUCCESS )
        {
            if ( NoteIfDeviceLost( submitted, "vkQueueSubmit", __FILE__, __LINE__ ) )
                m_Broken = true; // lost: no beat runs again
            // Never submitted, so never signalled: destroyed here (Release would wait it forever), and the beat's
            // fence covers the copy before the staging goes.
            vkDestroyFence( staging.Device, staging.Ready, nullptr );
            staging.Ready = VK_NULL_HANDLE;
            WaitSlots();
            VulkanSwapChain::ReleaseCapturedStaging( staging );
            FailCaptures( requests,
                          std::format( "the capture's fence submit failed: {}", VkResultToString( submitted ) ) );
            return;
        }

        std::shared_ptr<CaptureTracker> tracker = m_Captures;
        const bool                      posted  = m_Jobs.Submit(
             [tracker, staging, requests]() mutable noexcept
             {
                 DESERT_PROFILE_SCOPE( "LoadingPresenter: capture write" );
                 auto raw = VulkanSwapChain::ReadCapturedStaging( staging );
                 VulkanSwapChain::ReleaseCapturedStaging( staging );
                 if ( !raw.IsSuccess() )
                 {
                     for ( CaptureRequest& request : requests )
                         tracker->Finish( *request.Result,
                                                                Common::MakeFormattedError<bool>( "{}: {}", request.Path.string(),
                                                                                                  raw.GetError() ) );
                     return;
                 }
                 const auto packed = VulkanSwapChain::PackCapturedFrame( raw.GetValue() );
                 for ( CaptureRequest& request : requests )
                 {
                     if ( !packed.IsSuccess() )
                     {
                         tracker->Finish( *request.Result,
                                                                Common::MakeFormattedError<bool>( "{}: {}", request.Path.string(),
                                                                                                  packed.GetError() ) );
                         continue;
                     }
#if DESERT_DEV_INSTRUMENTS
                     std::error_code created;
                     if ( request.Path.has_parent_path() )
                         std::filesystem::create_directories( request.Path.parent_path(), created );
                     const auto& rgba    = packed.GetValue();
                     const int   width   = static_cast<int>( raw.GetValue().Width );
                     const int   height  = static_cast<int>( raw.GetValue().Height );
                     const int   written = stbi_write_png( request.Path.string().c_str(), width, height, 4,
                                                           rgba.data(), width * 4 );
                     if ( written != 0 )
                         tracker->Finish( *request.Result, Common::MakeSuccess( true ) );
                     else
                         tracker->Finish( *request.Result,
                                          Common::MakeFormattedError<bool>(
                                               "{}: stbi_write_png failed{}", request.Path.string(),
                                               created ? std::format( " (the folder: {})", created.message() )
                                                       : std::string{} ) );
#else
                     tracker->Finish( *request.Result,
                                      Common::MakeFormattedError<bool>(
                                           "{}: captures are a development instrument", request.Path.string() ) );
#endif
                 }
             },
             Common::JobPriority::Background );
        if ( !posted )
        {
            // The pool is shutting down and dropped the job unrun: its staging and its captures are taken back.
            VulkanSwapChain::ReleaseCapturedStaging( staging );
            FailCaptures( requests, "the job system is shutting down; the capture was not written" );
        }
    }

    // ── THE THREAD ──────────────────────────────────────────────────────────────────────────────────────────────

    void VulkanLoadingPresenter::Run() noexcept
    {
        const auto period = std::chrono::duration_cast<Clock::duration>(
             std::chrono::duration<double, std::milli>( Core::kLoadingPresentPeriodMs ) );
        std::unique_lock lock( m_ControlMutex );
        for ( ;; )
        {
            m_Control.wait( lock, [this]() { return m_Stop || m_Holding; } );
            if ( !m_Holding )
                return; // stopped while released
            if ( m_HoldRequested )
            {
                const Clock::time_point beatStart = Clock::now();
                lock.unlock();
                Beat();
                lock.lock();
                // The next beat starts one period after this one started; Release wakes it at once.
                m_Control.wait_until( lock, beatStart + period, [this]() { return !m_HoldRequested || m_Stop; } );
                continue;
            }
            lock.unlock();
            FinishHold();
            lock.lock();
            m_Holding = false;
            m_Control.notify_all();
        }
    }

    void VulkanLoadingPresenter::WaitSlots()
    {
        const VkDevice device = m_Device->GetVulkanLogicalDevice();
        for ( Slot& slot : m_Slots )
        {
            if ( !slot.Submitted )
                continue;
            const VkResult res = vkWaitForFences( device, 1, &slot.Done, VK_TRUE, UINT64_MAX );
            if ( res != VK_SUCCESS )
            {
                if ( NoteIfDeviceLost( res, "vkWaitForFences", __FILE__, __LINE__ ) )
                    m_Broken = true; // lost: no beat runs again
                LogOnce( kLogFence, std::format( "waiting a beat's fence failed: {}", VkResultToString( res ) ) );
            }
            slot.Submitted = false;
        }
    }

    void VulkanLoadingPresenter::FinishHold()
    {
        DESERT_PROFILE_SCOPE( "LoadingPresenter: finish hold" );
        WaitSlots();
        FreePictureImages();
        std::vector<CaptureRequest> unanswered;
        {
            const std::scoped_lock lock( m_StateMutex );
            unanswered.swap( m_CaptureRequests );
        }
        FailCaptures( unanswered, "the loading presenter was released before a present carried the capture" );
        // Every image this hold acquired was presented and every beat's work completed: the frame's next acquire
        // is the game's first.
        m_SwapChain->SetHeldByPresenter( false );
    }

    void VulkanLoadingPresenter::LogOnce( const uint32_t kind, const std::string& message )
    {
        if ( ( m_LoggedKinds & kind ) != 0 )
            return;
        m_LoggedKinds |= kind;
        LOG_ERROR( "[LoadingPresenter] {}", message );
    }

    // ── THE PICTURE'S IMAGES ────────────────────────────────────────────────────────────────────────────────────

    Common::BoolResultStr VulkanLoadingPresenter::EnsurePictureImages( const UI::LoadingScreenPicture& picture )
    {
        const auto format = PictureFormatFor( m_SwapChain->GetColorFormat() );
        if ( !format.IsSuccess() )
            return Common::MakeFormattedError<bool>( "{}", format.GetError() );
        if ( m_Images.Picture != VK_NULL_HANDLE && m_Images.Format == format.GetValue() &&
             m_Images.Width == picture.Width && m_Images.Height == picture.Height )
            return BOOLSUCCESS;

        WaitSlots(); // the images and the staging the previous beats read go now
        FreePictureImages();

        // The blit's three format features (VUID-vkCmdBlitImage-srcImage-01999, -dstImage-02000, -filter-02001).
        const VkPhysicalDevice physical = m_Device->GetPhysicalDevice()->GetVulkanPhysicalDevice();
        VkFormatProperties     pictureProps{};
        VkFormatProperties     surfaceProps{};
        vkGetPhysicalDeviceFormatProperties( physical, format.GetValue(), &pictureProps );
        vkGetPhysicalDeviceFormatProperties( physical, m_SwapChain->GetColorFormat(), &surfaceProps );
        const VkFormatFeatureFlags needSrc =
             VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ( ( pictureProps.optimalTilingFeatures & needSrc ) != needSrc )
            return Common::MakeFormattedError<bool>(
                 "the picture format {} cannot be a linear blit's source on this device",
                 static_cast<int>( format.GetValue() ) );
        if ( ( surfaceProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT ) == 0 )
            return Common::MakeFormattedError<bool>(
                 "the back buffer format {} cannot be a blit's destination on this device",
                 static_cast<int>( m_SwapChain->GetColorFormat() ) );

        VkImageCreateInfo imageInfo{ .sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                     .imageType   = VK_IMAGE_TYPE_2D,
                                     .format      = format.GetValue(),
                                     .extent      = { picture.Width, picture.Height, 1 },
                                     .mipLevels   = 1,
                                     .arrayLayers = 1,
                                     .samples     = VK_SAMPLE_COUNT_1_BIT,
                                     .tiling      = VK_IMAGE_TILING_OPTIMAL,
                                     .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                     .sharingMode   = VK_SHARING_MODE_EXCLUSIVE,
                                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        auto&             allocator         = Allocator();
        auto              pictureAllocation = allocator.RT_AllocateImage( "LoadingPresenterPicture", imageInfo,
                                                                          VMA_MEMORY_USAGE_GPU_ONLY, m_Images.Picture );
        if ( !pictureAllocation.IsSuccess() )
        {
            m_Images.Picture = VK_NULL_HANDLE;
            return Common::MakeFormattedError<bool>( "the picture image: {}", pictureAllocation.GetError() );
        }
        m_Images.PictureAllocation = pictureAllocation.GetValue();

        imageInfo.extent      = { 1, 1, 1 };
        auto accentAllocation = allocator.RT_AllocateImage( "LoadingPresenterAccent", imageInfo,
                                                            VMA_MEMORY_USAGE_GPU_ONLY, m_Images.Accent );
        if ( !accentAllocation.IsSuccess() )
        {
            m_Images.Accent = VK_NULL_HANDLE;
            FreePictureImages();
            return Common::MakeFormattedError<bool>( "the accent image: {}", accentAllocation.GetError() );
        }
        m_Images.AccentAllocation = accentAllocation.GetValue();

        const VkBufferCreateInfo bufferInfo{
             .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
             .size  = static_cast<VkDeviceSize>( picture.Width ) * picture.Height * 4u + 4u,
             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
        auto stagingAllocation = allocator.RT_AllocateBuffer( "LoadingPresenterStaging", bufferInfo,
                                                              VMA_MEMORY_USAGE_CPU_ONLY, m_Images.Staging );
        if ( !stagingAllocation.IsSuccess() )
        {
            m_Images.Staging = VK_NULL_HANDLE;
            FreePictureImages();
            return Common::MakeFormattedError<bool>( "the picture staging buffer: {}",
                                                     stagingAllocation.GetError() );
        }
        m_Images.StagingAllocation = stagingAllocation.GetValue();
        m_Images.Format            = format.GetValue();
        m_Images.Width             = picture.Width;
        m_Images.Height            = picture.Height;
        m_Images.Revision          = 0;
        m_Images.AccentTexel.reset();
        m_Images.Initialized = false;
        return BOOLSUCCESS;
    }

    void VulkanLoadingPresenter::FreePictureImages()
    {
        auto& allocator = Allocator();
        if ( m_Images.Picture != VK_NULL_HANDLE )
            allocator.RT_DestroyImage( m_Images.Picture,
                                       static_cast<VmaAllocation>( m_Images.PictureAllocation ) );
        if ( m_Images.Accent != VK_NULL_HANDLE )
            allocator.RT_DestroyImage( m_Images.Accent, static_cast<VmaAllocation>( m_Images.AccentAllocation ) );
        if ( m_Images.Staging != VK_NULL_HANDLE )
            allocator.RT_DestroyBuffer( m_Images.Staging,
                                        static_cast<VmaAllocation>( m_Images.StagingAllocation ) );
        m_Images = PictureImages{};
    }

    Common::BoolResultStr VulkanLoadingPresenter::WriteStaging( const UI::LoadingScreenPicture& picture,
                                                                const std::array<uint8_t, 4>&   accent )
    {
        const std::size_t pictureBytes = static_cast<std::size_t>( picture.Width ) * picture.Height * 4u;
        if ( picture.Rgba.size() != pictureBytes )
            return Common::MakeFormattedError<bool>( "the picture holds {} bytes, not {}x{} RGBA8",
                                                     picture.Rgba.size(), picture.Width, picture.Height );
        MappedMemory mapped = Allocator().MapMemory( static_cast<VmaAllocation>( m_Images.StagingAllocation ) );
        if ( const auto wrote = mapped.Write( picture.Rgba.data(), pictureBytes ); !wrote.IsSuccess() )
            return Common::MakeFormattedError<bool>( "the picture staging buffer: {}", wrote.GetError() );
        if ( const auto wrote = mapped.Write( accent.data(), accent.size(), pictureBytes ); !wrote.IsSuccess() )
            return Common::MakeFormattedError<bool>( "the accent texel: {}", wrote.GetError() );
        mapped.Unmap();
        return BOOLSUCCESS;
    }

    // ── THE BEAT ────────────────────────────────────────────────────────────────────────────────────────────────

    void VulkanLoadingPresenter::Beat()
    {
        DESERT_PROFILE_SCOPE( "LoadingPresenter: beat" );
        if ( m_Broken || !Graphic::DeviceLost::AllowWork() )
        {
            DropMovie( "the presenter stopped (a failed submit or the device lost)" );
            return;
        }

        // A rebuild requested while held (resize, OUT_OF_DATE) is this thread's: the frame boundary skips it.
        // Its Release idles the device, so the beats in flight are complete before the images go.
        // ONLY UNDER SkipFrames: under WorldFrames the game thread records frames that read the swap chain's
        // composite target and back buffer textures (RuntimeLayer::OnUIRender), which the rebuild re-creates; a
        // rebuild here would race them. There the request stays pending, an OUT_OF_DATE image is not presented
        // (the gap shows it) and the first frame boundary after Release applies it.
        const bool mayRebuild = m_Mode.load( std::memory_order_acquire ) == Core::LoadingHoldMode::SkipFrames;
        Common::ResultStr<bool> rebuilt = Common::MakeSuccess( false );
        if ( mayRebuild )
            rebuilt = m_SwapChain->ApplyRebuildForPresenter();
        if ( !rebuilt.IsSuccess() )
        {
            LogOnce( kLogRebuild, std::format( "the swap chain rebuild failed: {}", rebuilt.GetError() ) );
            DropMovie( "the swap chain rebuild failed" );
            return;
        }
        if ( m_SwapChain->GetWidth() == 0 || m_SwapChain->GetHeight() == 0 )
            return; // minimised: nothing to present until the window has an area again

        const uint32_t slotIndex = static_cast<uint32_t>( m_Beat % kSlots );
        Slot&          slot      = m_Slots[slotIndex];
        const VkDevice device    = m_Device->GetVulkanLogicalDevice();
        if ( slot.Submitted )
        {
            DESERT_PROFILE_WAIT( "LoadingPresenter: slot fence" );
            const Clock::time_point waitStart = Clock::now();
            const VkResult          waited    = vkWaitForFences( device, 1, &slot.Done, VK_TRUE, UINT64_MAX );
            NoteSlotWait( Clock::now() - waitStart );
            if ( waited != VK_SUCCESS )
            {
                if ( NoteIfDeviceLost( waited, "vkWaitForFences", __FILE__, __LINE__ ) )
                    m_Broken = true; // lost: no beat runs again
                LogOnce( kLogFence,
                         std::format( "waiting a beat's fence failed: {}", VkResultToString( waited ) ) );
                return;
            }
            slot.Submitted = false;
        }

        std::shared_ptr<const UI::LoadingScreenPicture> picture;
        float                                           fraction = 0.0f;
        std::string                                     stage;
        std::optional<glm::vec4>                        accent;
        std::shared_ptr<Core::LoadingMovie>             movie;
        {
            const std::scoped_lock lock( m_StateMutex );
            picture  = m_Picture;
            fraction = m_Fraction;
            stage    = m_Stage;
            accent   = m_Accent;
            movie    = m_Movie;
        }

        // The movie, while it plays, is this thread's to advance; its picture replaces the loading picture. Before
        // its first picture is converted the loading picture stays up; once it is Finished it is let go here and
        // the loading picture (with its motion) is back on this very beat.
        std::shared_ptr<const UI::LoadingScreenPicture> moviePicture;
        if ( movie )
        {
            if ( !movie->Finished() )
                moviePicture = movie->Beat();
            if ( movie->Finished() )
            {
                moviePicture.reset();
                {
                    const std::scoped_lock lock( m_StateMutex );
                    if ( m_Movie == movie )
                        m_Movie.reset();
                }
                movie.reset();
            }
        }
        const bool movieBeat = moviePicture != nullptr && moviePicture->Width > 0 && moviePicture->Height > 0;
        if ( movieBeat )
        {
            picture = std::move( moviePicture );
            stage   = "movie";
        }
        if ( !picture || picture->Width == 0 || picture->Height == 0 )
            return; // nothing posted yet: the gap since the hold keeps growing and says so

        if ( const auto ensured = EnsurePictureImages( *picture ); !ensured.IsSuccess() )
        {
            LogOnce( kLogResources, ensured.GetError() );
            DropMovie( "the picture images could not be created" );
            return;
        }

        // The accent texel as the picture's bytes are: sRGB-encoded (LoadingScreenPicture::Rgba), so the blit
        // encodes both alike. The cover paints the same colour (BootCoverHost: convertLinearToSRGB).
        std::array<uint8_t, 4> accentTexel{ 0, 0, 0, 255 };
        if ( accent )
        {
            const glm::vec3 srgb = glm::convertLinearToSRGB( glm::clamp( glm::vec3( *accent ), 0.0f, 1.0f ) );
            for ( int c = 0; c < 3; ++c )
                accentTexel[c] = static_cast<uint8_t>( std::lround( srgb[c] * 255.0f ) );
        }
        else if ( !movieBeat )
            LogOnce( kLogAccent,
                     "no accent posted (the host posts LoadingScreenSettings::Accent with its picture): the bar "
                     "fill and the spinner are not drawn" );

        const bool upload = m_Images.Revision != picture->Revision || m_Images.Revision == 0 ||
                            m_Images.Movie != movieBeat || m_Images.AccentTexel != std::optional( accentTexel );
        if ( upload )
        {
            WaitSlots(); // the other slot's beat may still be reading the staging copy
            if ( const auto wrote = WriteStaging( *picture, accentTexel ); !wrote.IsSuccess() )
            {
                LogOnce( kLogResources, wrote.GetError() );
                DropMovie( "the picture could not be staged" );
                return;
            }
        }

        // The motion in window pixels (the picture's), from the progress style the layout carries: Bar is empty
        // unless the style is Bar, Spinner unless it is Spinner. The movie has none.
        std::vector<UI::LoadingRect> motion;
        if ( accent && !movieBeat )
        {
            Project::LoadingScreenSettings style;
            style.Accent    = *accent;
            style.Progress  = picture->Layout.Bar.Width > 0       ? Project::LoadingProgressStyle::Bar
                              : picture->Layout.Spinner.Width > 0 ? Project::LoadingProgressStyle::Spinner
                                                                  : Project::LoadingProgressStyle::None;
            const double ms = std::chrono::duration<double, std::milli>( Clock::now() - m_Created ).count();
            motion          = UI::LoadingScreenMotion( picture->Layout, style, fraction, ms );
        }

        uint32_t imageIndex = 0;
        {
            DESERT_PROFILE_WAIT( "LoadingPresenter: acquire" );
            const auto acquired = m_SwapChain->AcquireForPresenter( slot.ImageAcquired, imageIndex );
            if ( !acquired.IsSuccess() )
            {
                LogOnce( kLogAcquire, std::format( "acquire failed: {}", acquired.GetError() ) );
                DropMovie( "the swap chain image could not be acquired" );
                return;
            }
            if ( !Graphic::SignalsSemaphore( acquired.GetValue() ) )
            {
                if ( !mayRebuild )
                {
                    LogOnce( kLogRebuild,
                             "the swap chain is out of date under WorldFrames: no present until Release "
                             "(the frame boundary applies the rebuild)" );
                    DropMovie( "the swap chain is out of date under WorldFrames until Release" );
                }
                return; // OUT_OF_DATE: the rebuild was requested; SkipFrames applies it on the next beat
            }
        }

        // A render-complete semaphore per image: a present's wait is consumed once that image is acquired again.
        const VkSemaphoreCreateInfo semaphoreInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        while ( m_RenderComplete.size() <= imageIndex )
        {
            VkSemaphore    semaphore = VK_NULL_HANDLE;
            const VkResult created   = vkCreateSemaphore( device, &semaphoreInfo, nullptr, &semaphore );
            if ( created != VK_SUCCESS )
            {
                // The image is acquired and must go back: presented with the acquire's own wait would be wrong,
                // so the presenter stops (logged); Release still hands the swap chain back.
                m_Broken = true;
                LogOnce( kLogSubmit, std::format( "vkCreateSemaphore: {}; the presenter stops",
                                                  VkResultToString( created ) ) );
                return;
            }
            m_RenderComplete.push_back( semaphore );
        }

        // The capture's copy rides this beat: the requests asked so far are carried by this present.
        std::vector<CaptureRequest> captures;
        {
            const std::scoped_lock lock( m_StateMutex );
            captures.swap( m_CaptureRequests );
        }
        VkBuffer captureBuffer     = VK_NULL_HANDLE;
        void*    captureAllocation = nullptr;
        if ( !captures.empty() )
        {
            const auto source = m_SwapChain->CapturePixelSource();
            if ( !source.IsSuccess() )
                FailCaptures( captures, source.GetError() );
            else
            {
                const VkBufferCreateInfo bufferInfo{ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                                     .size = static_cast<VkDeviceSize>( m_SwapChain->GetWidth() ) *
                                                             m_SwapChain->GetHeight() *
                                                             Graphic::BytesPerPixel( source.GetValue() ),
                                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
                auto allocated = Allocator().RT_AllocateBuffer( "LoadingPresenterCapture", bufferInfo,
                                                                VMA_MEMORY_USAGE_GPU_TO_CPU, captureBuffer );
                if ( !allocated.IsSuccess() )
                {
                    captureBuffer = VK_NULL_HANDLE;
                    FailCaptures( captures,
                                  std::format( "the capture staging buffer: {}", allocated.GetError() ) );
                }
                else
                    captureAllocation = allocated.GetValue();
            }
        }

        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkSubmitInfo         submit{ .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                           .waitSemaphoreCount   = 1,
                                           .pWaitSemaphores      = &slot.ImageAcquired,
                                           .pWaitDstStageMask    = &waitStage,
                                           .commandBufferCount   = 1,
                                           .pCommandBuffers      = &slot.Commands,
                                           .signalSemaphoreCount = 1,
                                           .pSignalSemaphores    = &m_RenderComplete[imageIndex] };
        const auto recorded = RecordBeat( slot, imageIndex, *picture, upload, movieBeat, motion, captureBuffer );
        VkResult   submitted = VK_ERROR_INITIALIZATION_FAILED;
        if ( !recorded.IsSuccess() )
            LogOnce( kLogSubmit, std::format( "recording the beat failed: {}", recorded.GetError() ) );
        else if ( const VkResult reset = vkResetFences( device, 1, &slot.Done ); reset != VK_SUCCESS )
            LogOnce( kLogSubmit, std::format( "vkResetFences: {}", VkResultToString( reset ) ) );
        else
        {
            // SubmitToQueue and PresentForPresenter each take the device's queue lock (LockQueues) inside.
            submitted = m_Device->SubmitToQueue( m_Device->GetGraphicsQueue(), 1, &submit, slot.Done );
        }

        if ( submitted != VK_SUCCESS )
        {
            m_Broken = true;
            const bool lost = NoteIfDeviceLost( submitted, "vkQueueSubmit", __FILE__, __LINE__ );
            LogOnce( kLogSubmit, std::format( "the beat's submit failed: {}{}; the presenter stops",
                                              VkResultToString( submitted ), lost ? " (device lost)" : "" ) );
            if ( captureBuffer != VK_NULL_HANDLE )
                Allocator().RT_DestroyBuffer( captureBuffer, static_cast<VmaAllocation>( captureAllocation ) );
            FailCaptures( captures, "the beat that carried the capture was not submitted" );
            return;
        }
        slot.Submitted = true;
        ++m_Beat;
        if ( upload )
        {
            m_Images.Revision    = picture->Revision;
            m_Images.Movie       = movieBeat;
            m_Images.AccentTexel = accentTexel;
            m_Images.Initialized = true;
        }

        if ( const auto presented = m_SwapChain->PresentForPresenter( imageIndex, m_RenderComplete[imageIndex] );
             !presented.IsSuccess() )
        {
            LogOnce( kLogPresent, presented.GetError() );
            DropMovie( "the present failed" );
        }
        else
        {
            NotePresent( Clock::now(), stage );
            if ( movieBeat )
                movie->NotifyPresented(); // the picture its last Beat returned is on screen
        }

        if ( captureBuffer != VK_NULL_HANDLE )
            PostCapture( captureBuffer, captureAllocation, std::move( captures ) );
    }

    Common::BoolResultStr VulkanLoadingPresenter::RecordBeat( const Slot& slot, const uint32_t imageIndex,
                                                              const UI::LoadingScreenPicture& picture,
                                                              const bool upload, const bool letterbox,
                                                              const std::vector<UI::LoadingRect>& motion,
                                                              VkBuffer                            captureBuffer )
    {
        const VkCommandBuffer cmd = slot.Commands;
        if ( const VkResult res = vkResetCommandBuffer( cmd, 0 ); res != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "vkResetCommandBuffer: {}", VkResultToString( res ) );
        const VkCommandBufferBeginInfo begin{ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        if ( const VkResult res = vkBeginCommandBuffer( cmd, &begin ); res != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "vkBeginCommandBuffer: {}", VkResultToString( res ) );

        if ( upload )
        {
            const VkImageLayout from =
                 m_Images.Initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            for ( VkImage image : { m_Images.Picture, m_Images.Accent } )
                Utils::InsertImageMemoryBarrier(
                     cmd, image, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, from,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );
            const VkBufferImageCopy pictureCopy{
                 .bufferOffset     = 0,
                 .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                 .imageExtent      = { picture.Width, picture.Height, 1 } };
            vkCmdCopyBufferToImage( cmd, m_Images.Staging, m_Images.Picture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &pictureCopy );
            const VkBufferImageCopy accentCopy{
                 .bufferOffset     = static_cast<VkDeviceSize>( picture.Width ) * picture.Height * 4u,
                 .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                 .imageExtent      = { 1, 1, 1 } };
            vkCmdCopyBufferToImage( cmd, m_Images.Staging, m_Images.Accent, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &accentCopy );
            for ( VkImage image : { m_Images.Picture, m_Images.Accent } )
                Utils::InsertImageMemoryBarrier(
                     cmd, image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );
        }

        // The acquired image: its old contents are not kept (the picture covers it); the acquire semaphore is
        // waited at TRANSFER, the stage this barrier starts from.
        const VkImage target = m_SwapChain->GetSwapChainVKImage()[imageIndex];
        Utils::InsertImageMemoryBarrier( cmd, target, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );

        const int32_t targetW = static_cast<int32_t>( m_SwapChain->GetWidth() );
        const int32_t targetH = static_cast<int32_t>( m_SwapChain->GetHeight() );

        // Where the picture lands: the whole image, or (the movie) the largest rect of its aspect, centred, on
        // black - fit to the extent of this beat, so a rebuilt swap chain letterboxes the same picture anew.
        VkOffset3D dst0{ 0, 0, 0 };
        VkOffset3D dst1{ targetW, targetH, 1 };
        if ( letterbox )
        {
            const double  fit = std::min( static_cast<double>( targetW ) / picture.Width,
                                          static_cast<double>( targetH ) / picture.Height );
            const int32_t w = std::clamp( static_cast<int32_t>( std::lround( picture.Width * fit ) ), 1, targetW );
            const int32_t h = std::clamp( static_cast<int32_t>( std::lround( picture.Height * fit ) ), 1, targetH );
            dst0            = { ( targetW - w ) / 2, ( targetH - h ) / 2, 0 };
            dst1            = { dst0.x + w, dst0.y + h, 1 };

            const VkClearColorValue black{ .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
            vkCmdClearColorImage( cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &kColorRange );
            // The picture lands on the cleared pixels: write after write on the same image.
            Utils::InsertImageMemoryBarrier( cmd, target, VK_ACCESS_TRANSFER_WRITE_BIT,
                                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );
        }
        const bool scaled = static_cast<uint32_t>( dst1.x - dst0.x ) != picture.Width ||
                            static_cast<uint32_t>( dst1.y - dst0.y ) != picture.Height;
        const VkImageBlit full = FullBlit( picture.Width, picture.Height, dst0, dst1 );
        vkCmdBlitImage( cmd, m_Images.Picture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &full,
                        scaled ? VK_FILTER_LINEAR : VK_FILTER_NEAREST );

        if ( !motion.empty() )
        {
            // The motion lands on the picture's pixels: write after write on the same image.
            Utils::InsertImageMemoryBarrier( cmd, target, VK_ACCESS_TRANSFER_WRITE_BIT,
                                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );
            const double             sx = static_cast<double>( targetW ) / picture.Width;
            const double             sy = static_cast<double>( targetH ) / picture.Height;
            std::vector<VkImageBlit> rects;
            rects.reserve( motion.size() );
            for ( const UI::LoadingRect& rect : motion )
            {
                const int32_t x0 = std::clamp( static_cast<int32_t>( std::lround( rect.X * sx ) ), 0, targetW );
                const int32_t y0 = std::clamp( static_cast<int32_t>( std::lround( rect.Y * sy ) ), 0, targetH );
                const int32_t x1 =
                     std::clamp( static_cast<int32_t>( std::lround( ( rect.X + rect.Width ) * sx ) ), 0, targetW );
                const int32_t y1 = std::clamp(
                     static_cast<int32_t>( std::lround( ( rect.Y + rect.Height ) * sy ) ), 0, targetH );
                if ( x1 <= x0 || y1 <= y0 )
                    continue;
                rects.push_back( FullBlit( 1, 1, { x0, y0, 0 }, { x1, y1, 1 } ) );
            }
            if ( !rects.empty() )
                vkCmdBlitImage( cmd, m_Images.Accent, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>( rects.size() ),
                                rects.data(), VK_FILTER_NEAREST );
        }

        if ( captureBuffer != VK_NULL_HANDLE )
        {
            // Read between the last write and the present, while the image is still this beat's (the frame
            // capture's rule: after the present it belongs to the presentation engine).
            Utils::InsertImageMemoryBarrier( cmd, target, VK_ACCESS_TRANSFER_WRITE_BIT,
                                             VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, kColorRange );
            const VkBufferImageCopy copy{
                 .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                 .imageExtent      = { static_cast<uint32_t>( targetW ), static_cast<uint32_t>( targetH ), 1 } };
            vkCmdCopyImageToBuffer( cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, captureBuffer, 1, &copy );
            Utils::InsertImageMemoryBarrier( cmd, target, VK_ACCESS_TRANSFER_READ_BIT, 0,
                                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                             kColorRange );
        }
        else
            Utils::InsertImageMemoryBarrier( cmd, target, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                             kColorRange );

        if ( const VkResult res = vkEndCommandBuffer( cmd ); res != VK_SUCCESS )
            return Common::MakeFormattedError<bool>( "vkEndCommandBuffer: {}", VkResultToString( res ) );
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic::API::Vulkan

namespace Desert::Core
{
    Common::ResultStr<std::unique_ptr<LoadingPresenter>>
    CreateLoadingPresenter( const std::shared_ptr<Engine::Device>&     device,
                            const std::shared_ptr<Graphic::SwapChain>& swapChain )
    {
        using Graphic::API::Vulkan::VulkanLoadingPresenter;
        // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast) - the Vulkan backend's own objects.
        auto created = VulkanLoadingPresenter::Create(
             std::static_pointer_cast<Graphic::API::Vulkan::VulkanLogicalDevice>( device ),
             std::static_pointer_cast<Graphic::API::Vulkan::VulkanSwapChain>( swapChain ),
             Common::JobSystem::Get() );
        // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
        if ( !created.IsSuccess() )
            return Common::MakeFormattedError<std::unique_ptr<LoadingPresenter>>( "{}", created.GetError() );
        return Common::MakeSuccess( std::unique_ptr<LoadingPresenter>( created.ExtractValue() ) );
    }
} // namespace Desert::Core
