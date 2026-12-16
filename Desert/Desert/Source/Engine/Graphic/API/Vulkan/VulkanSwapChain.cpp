#include <Engine/Graphic/API/Vulkan/VulkanSwapChain.hpp>
#include <Engine/Core/GlfwVulkan.hpp> // glfwCreateWindowSurface: called here, so named here

#include <Common/Core/DevInstruments.hpp>
#include <Common/Core/Profiler.hpp>

#include <algorithm>
#include <Common/Settings/DisplaySettings.hpp>
#include <Engine/Graphic/DisplayOutput.hpp>

#include <format>
#include <span>
#include <utility>
#include <rflcpp/rfl/enums.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFramebuffer.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanRenderer.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanRenderGraph.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp>
#include <Engine/Graphic/Renderer.hpp>

#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Graphic/DeviceLost.hpp>
#include <Engine/Graphic/PixelPack.hpp> // the one packer both readbacks share

#include <cstring> // std::memcpy — the mapped staging buffer

namespace Desert::Graphic::API::Vulkan
{
    VulkanSwapChain::VulkanSwapChain( const GLFWwindow* window ) : SwapChain( window )
    {
    }

    VulkanSwapChain::~VulkanSwapChain()
    {
        // Tickets nobody released (a shot abandoned by shutdown): nothing resolves them any more, since a
        // resolving worker holds the swap chain alive. Freed BEFORE Release(): reverse construction order - the
        // tickets were taken from this swapchain, so they go while the device and the swapchain they were copied
        // from still stand, and Release()'s device-idle wait finds no capture fence of ours outstanding.
        for ( auto& [id, staging] : m_Tickets )
            ReleaseCapturedStaging( staging );
        m_Tickets.clear();
        Release();
        // The surface outlives every Release() (a resize rebuilds the swapchain on the same surface) and dies
        // only here, before the platform window it was made from: the window's destructor resets this
        // swapchain ahead of glfwDestroyWindow. Without a renderer context the instance is already gone and
        // took the surface with it.
        if ( m_Surface != VK_NULL_HANDLE && m_Instance != VK_NULL_HANDLE &&
             EngineContext::GetInstance().GetRendererContext() )
            vkDestroySurfaceKHR( m_Instance, m_Surface, nullptr );
        m_Surface = VK_NULL_HANDLE;
    }

    Common::BoolResultStr VulkanSwapChain::Init( const std::shared_ptr<Engine::Device>& device )
    {
        const auto vkLogicalDevice = SP_CAST( VulkanLogicalDevice, device );
        m_LogicalDevice            = std::weak_ptr<VulkanLogicalDevice>( vkLogicalDevice );

        // THE SURFACE IS NOT MADE HERE (LOADING-GAP-3, SwapChainSurface.hpp): this runs on a JobSystem job at
        // boot, and glfwCreateWindowSurface is the AppKit-only part. A swap chain asked for before its surface
        // refuses.
        if ( m_Surface == VK_NULL_HANDLE )
            return Common::MakeError( "the swap chain has no presentation surface: "
                                      "Graphic::CreateSwapChainSurface must run on the main "
                                      "thread before SwapChain::CreateSwapChain." );
        return GetImageFormatAndColorSpace( vkLogicalDevice );
    }

    Common::BoolResultStr VulkanSwapChain::InitSurface( const VulkanLogicalDevice& device )
    {
        if ( m_Surface != VK_NULL_HANDLE )
            return BOOLSUCCESS;

        // A surface that failed to appear leaves m_Surface at VK_NULL_HANDLE, and every capability query, format
        // probe and swapchain creation after it is then asked about nothing. Not NoteIfDeviceLost: it is a
        // GLFW/platform failure at startup, before there is a device to lose.
        const VkInstance instance = VulkanContext::GetVulkanInstance();
        const VkResult   surfaced =
             glfwCreateWindowSurface( instance, const_cast<GLFWwindow*>( m_Window ), nullptr, &m_Surface );
        if ( surfaced != VK_SUCCESS )
        {
            m_Surface = VK_NULL_HANDLE;
            return Common::MakeFormattedError<bool>( "glfwCreateWindowSurface failed: {}",
                                                     VkResultToString( surfaced ) );
        }
        m_Instance = instance;

        // The engine presents on its graphics queue (VulkanSwapChainOutput::Present, the loading presenter): a
        // surface that family cannot present to is refused here, by name, not at the first present.
        const auto&    physical  = *device.GetPhysicalDevice();
        VkBool32       supported = VK_FALSE;
        const VkResult asked     = vkGetPhysicalDeviceSurfaceSupportKHR(
             physical.GetVulkanPhysicalDevice(), physical.GetGraphicsFamily(), m_Surface, &supported );
        if ( asked != VK_SUCCESS || supported != VK_TRUE )
            return Common::MakeFormattedError<bool>(
                 "the window surface cannot be presented from the graphics queue family {} ({})",
                 physical.GetGraphicsFamily(), VkResultToString( asked ) );
        return BOOLSUCCESS;
    }

    Common::ResultStr<bool> VulkanSwapChain::CreateSwapChain( const std::shared_ptr<Engine::Device>& device,
                                                              uint32_t* width, uint32_t* height )
    {
        // A swapchain cannot be built on a device that no longer exists, and TRYING is what killed the
        // process: `VkResult is 'VK_ERROR_DEVICE_LOST' in VulkanSwapChain.cpp:165` was the last line of the
        // crash, an abort inside VK_CHECK_RESULT over a result that was entirely expected by then.
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeError<bool>(
                 "the device is lost; refusing to build a swapchain on it. See the [DeviceLost] line above "
                 "for the cause — this is a consequence of it, not a separate failure." );

        const auto vkLogicalDevice = SP_CAST( VulkanLogicalDevice, device );
        const auto& lDevice = vkLogicalDevice->GetVulkanLogicalDevice();

        if ( const auto initialized = Init( device ); !initialized.IsSuccess() )
            return initialized;

        auto oldSwapchain = m_SwapChain;

        // Before the present mode is resolved below: until a surface was probed the catalog offers FIFO alone,
        // and VSync Off silently fell back to it.
        vkLogicalDevice->GetPhysicalDevice()->ProbeSurface( m_Surface );
        const auto& pDevice = vkLogicalDevice->GetPhysicalDevice()->GetVulkanPhysicalDevice();
        
        VkSurfaceCapabilitiesKHR surfCaps;
        VK_CHECK_RESULT( vkGetPhysicalDeviceSurfaceCapabilitiesKHR( pDevice, m_Surface, &surfCaps ) );

        // maxImageCount == 0 means "no upper limit". Passing hi < lo to std::clamp is undefined
        // behaviour, so substitute the desired count as the ceiling in that case.
        const uint32_t desiredImageCount = surfCaps.minImageCount + 1;
        const uint32_t maxImageCount =
             surfCaps.maxImageCount > 0 ? surfCaps.maxImageCount : desiredImageCount;
        uint32_t numberOfSwapChainImages =
             std::clamp( desiredImageCount, surfCaps.minImageCount, maxImageCount );

        // The present mode is the DISPLAY SETTING resolved against the device's catalog (SCAL1): the catalog's
        // PresentModes list is what the surface offers, and Scalability::ResolvePresentMode is the one walk
        // (VSync on -> FIFO; off -> IMMEDIATE, else MAILBOX, else FIFO with a reason). The swapchain no longer
        // walks the surface's modes itself, so the settings UI, the resolver and the swapchain cannot disagree.
        // ARCH-AUDIT A: the copy it reads is the one ProbeSurface just republished (VulkanPhysicalDevice::
        // PublishCatalog -> EngineContext::RefreshCapabilities), not the FIFO-only one taken at device creation;
        // the verify is the census that the two never drift apart again.
        const auto& presentCatalog = EngineContext::GetInstance().GetCapabilities().Catalog;
        DESERT_VERIFY( presentCatalog.PresentModes == vkLogicalDevice->GetCapabilities().Catalog.PresentModes );
        const Common::Scalability::ResolvedPresentMode present =
             Common::Scalability::ResolvePresentMode( m_Display, presentCatalog );
        VkPresentModeKHR swapchainPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        switch ( present.Mode )
        {
            case Common::Scalability::PresentMode::Fifo:
                swapchainPresentMode = VK_PRESENT_MODE_FIFO_KHR;
                break;
            case Common::Scalability::PresentMode::FifoRelaxed:
                swapchainPresentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
                break;
            case Common::Scalability::PresentMode::Mailbox:
                swapchainPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
                break;
            case Common::Scalability::PresentMode::Immediate:
                swapchainPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                break;
        }
        // Braced: the LOG_* macros expand to more than one statement, so an unbraced if/else does not pair.
        if ( present.Reason.empty() )
        {
            LOG_INFO( "[SwapChain] Present mode: {} (VSync {})", rfl::enum_to_string( present.Mode ),
                      m_Display.VSync ? "on" : "off" );
        }
        else
        {
            LOG_WARN( "[SwapChain] Present mode: {} (VSync {}): {}", rfl::enum_to_string( present.Mode ),
                      m_Display.VSync ? "on" : "off", present.Reason );
        }

        VkSurfaceTransformFlagsKHR preTransform;
        if ( surfCaps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR )
            preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        else
            preTransform = surfCaps.currentTransform;

        // THE SURFACE DECIDES THE EXTENT, which is why a rebuild at the window's last known size still ends
        // up 0x0 on a minimised window: whatever the caller asked for is overwritten here. Both halves of that
        // rule now live in Graphic::ResolveSurfaceExtent, so "minimised" is a case a test can state without a
        // device.
        const Graphic::ViewExtent resolved = Graphic::ResolveSurfaceExtent(
             Graphic::ViewExtent{ surfCaps.currentExtent.width, surfCaps.currentExtent.height },
             Graphic::ViewExtent{ *width, *height } );

        // REFUSED BEFORE ANYTHING IS CREATED. A 0-pixel extent reached an image creation below, which
        // refuses it with VK_ERROR_INITIALIZATION_FAILED -- and that refusal goes through VK_CHECK_RESULT, which
        // breaks into the debugger. That was the reported crash on minimising the editor on Windows. Rebuild()
        // already declines to get this far, so reaching here means the surface lost its area between that check
        // and this one; the frame loop retries.
        if ( !Graphic::IsUsableViewExtent( resolved ) )
            return Common::MakeFormattedError<bool>(
                 "the surface reports a {}x{} extent, which no swapchain image can be created at (a minimised "
                 "window reports 0x0); refusing to build a swapchain until it has drawable area again.",
                 resolved.Width, resolved.Height );

        const VkExtent2D swapchainExtent = { resolved.Width, resolved.Height };
        *width                           = resolved.Width;
        *height                          = resolved.Height;

        m_Width  = *width;
        m_Height = *height;

        VkSwapchainCreateInfoKHR swapChainCreateInfo{};
        swapChainCreateInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        swapChainCreateInfo.surface          = m_Surface;
        swapChainCreateInfo.minImageCount    = numberOfSwapChainImages;
        swapChainCreateInfo.imageColorSpace  = m_ColorSpace;
        swapChainCreateInfo.imageFormat      = m_ColorFormat;
        swapChainCreateInfo.presentMode      = swapchainPresentMode;
        swapChainCreateInfo.imageExtent      = swapchainExtent;
        swapChainCreateInfo.imageArrayLayers = 1;
        // TRANSFER_SRC IS ASKED FOR, NOT ASSUMED, and the answer is remembered rather than re-derived.
        //
        // Reading a presented frame back is the only way to photograph the INTERFACE: ImGui is recorded
        // into the swapchain render pass (VulkanImGuiLayer::End), so the scene's own final image — which is
        // what every capture in this engine read until now — contains no panel, no menu and no dialog.
        // Copying out of a swapchain image requires this usage bit, and the spec does not promise a surface
        // supports it.
        //
        // A surface that refuses it must produce a NAMED refusal at the point of capture, never a silent
        // fall back to the scene image: a picture of the 3D viewport delivered under the name of a picture
        // of the editor is evidence of the wrong subject, which is worse than no evidence at all.
        m_SupportsFrameReadback = ( surfCaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT ) != 0;
        if ( !m_SupportsFrameReadback )
        {
            LOG_WARN( "[SwapChain] the surface does not support TRANSFER_SRC; presented frames cannot be "
                      "read back, so full-window capture will refuse rather than substitute the viewport." );
        }

        swapChainCreateInfo.imageUsage = ( VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT );
        if ( m_SupportsFrameReadback )
            swapChainCreateInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        // The device's sharing rule, as for every image the engine creates (VulkanResourceSharing.hpp): the render
        // graph realises its fork/join pairs without family indices, which is valid only on a CONCURRENT image,
        // and the backbuffer is a graph resource like any other. The info points into the device's own copy.
        const VulkanResourceSharing& sharing      = vkLogicalDevice->GetPhysicalDevice()->GetResourceSharing();
        swapChainCreateInfo.imageSharingMode      = sharing.IsConcurrent() ? VK_SHARING_MODE_CONCURRENT
                                                                           : VK_SHARING_MODE_EXCLUSIVE;
        swapChainCreateInfo.queueFamilyIndexCount = sharing.IsConcurrent() ? sharing.FamilyCount : 0u;
        swapChainCreateInfo.pQueueFamilyIndices   = sharing.IsConcurrent() ? sharing.Families.data() : nullptr;
        swapChainCreateInfo.preTransform          = (VkSurfaceTransformFlagBitsKHR)preTransform;
        swapChainCreateInfo.clipped               = VK_TRUE;
        swapChainCreateInfo.compositeAlpha        = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        swapChainCreateInfo.oldSwapchain          = oldSwapchain;

        // NOT VK_CHECK_RESULT, and this is the line the whole task is named after. This function has an
        // error channel of its own, so a failure here can be REPORTED instead of aborting the process; the
        // macro's abort is for invariants, and "the device died while we were rebuilding" is not one.
        const VkResult created = vkLogicalDevice->GetPresentationDispatch().vkCreateSwapchainKHR(
             lDevice, &swapChainCreateInfo, nullptr, &m_SwapChain );
        if ( created != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( created, "vkCreateSwapchainKHR", __FILE__, __LINE__ );
            return Common::MakeFormattedError<bool>( "vkCreateSwapchainKHR failed: {}",
                                                     VkResultToString( created ) );
        }

        if ( oldSwapchain != VK_NULL_HANDLE )
        {
            for ( auto& imageView : m_SwapChainImages.ImagesView )
                vkDestroyImageView( lDevice, imageView, nullptr );
            vkLogicalDevice->GetPresentationDispatch().vkDestroySwapchainKHR( lDevice, oldSwapchain, nullptr );
        }

        uint32_t swapChainImagesCount = 0u;
        VK_CHECK_RESULT( vkLogicalDevice->GetPresentationDispatch().vkGetSwapchainImagesKHR(
             lDevice, m_SwapChain, &swapChainImagesCount, VK_NULL_HANDLE ) );
        m_SwapChainImages.Images.resize( swapChainImagesCount );
        m_SwapChainImages.ImagesView.resize( swapChainImagesCount );

        if ( !Engine::FrameManager::GetInstance().AdoptSwapchainImageCount( swapChainImagesCount ) )
            return Common::MakeFormattedError<bool>(
                 "the rebuilt swapchain has {} image(s) where the first had {}; the per-frame semaphores, fences "
                 "and command buffers are sized by the first count and cannot follow a change.",
                 swapChainImagesCount, Engine::FrameManager::GetInstance().GetMaxFramesInFlight() );
        VK_CHECK_RESULT( vkLogicalDevice->GetPresentationDispatch().vkGetSwapchainImagesKHR(
             lDevice, m_SwapChain, &swapChainImagesCount, m_SwapChainImages.Images.data() ) );

        for ( uint32_t i = 0; i < swapChainImagesCount; i++ )
        {
            const auto& createdImageView =
                 Utils::CreateImageView( lDevice, m_SwapChainImages.Images[i],
                                         m_ColorFormat, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 1U, 1U );
            if ( !createdImageView.IsSuccess() ) return Common::MakeError<bool>( createdImageView.GetError() );
            m_SwapChainImages.ImagesView[i] = createdImageView.GetValue();
        }
        // The graph handles wrap the images just fetched; any handle of the previous images is dropped here.
        m_BackBufferGraphTextures.assign( swapChainImagesCount, nullptr );

        if ( !m_Output )
        {
            // Once per swapchain object and never on a rebuild: the output's semaphores are per frame slot,
            // and a rebuild does not change the slots (FrameManager::AdoptSwapchainImageCount).
            m_Output = std::make_unique<VulkanSwapChainOutput>( this );
            if ( const auto initialized = m_Output->Init(); !initialized.IsSuccess() )
                return Common::MakeFormattedError<bool>( "the swapchain output: {}", initialized.GetError() );
        }

        FramebufferSpecification fbSpec;
        fbSpec.Width = m_Width;
        fbSpec.Height = m_Height;
        fbSpec.DebugName = "SwapchainFramebufferWrapper";
        // BGRA8F to match the actual swapchain colour format (VK_FORMAT_B8G8R8A8_UNORM). This wrapper's render
        // pass is what the runtime builds its present/UI pipelines against, so its attachment format must match
        // the back buffer the present graph node draws into (ImportBackBuffer) — else the pipeline is
        // render-pass-incompatible (was (ImageFormat)0 == RGBA8F, tripping VUID-vkCmdDraw-renderPass-02684).
        fbSpec.Attachments.Attachments = { BackBufferFormat() };
        fbSpec.PresentTarget           = true; // build its render pass to match the actual present pass
        m_CompositeFramebuffer = std::make_shared<VulkanFramebuffer>( fbSpec );
        // The wrapper whose render pass every present/UI pipeline is built against. A failure here is not
        // a degraded frame, it is a pipeline compiled against nothing — so the swapchain refuses, which
        // it already does for the framebuffers above and could not for this one until RT_Invalidate was
        // made NO_DISCARD.
        const auto composite =
             std::static_pointer_cast<VulkanFramebuffer>( m_CompositeFramebuffer )->RT_Invalidate();
        if ( !composite.IsSuccess() )
            return Common::MakeFormattedError<bool>( "the swapchain composite framebuffer: {}",
                                                     composite.GetError() );

        return Common::MakeSuccess( true );
    }

    namespace
    {
        // The log's names for the pairs the display outputs use (the scenario reads them from editor.log).
        std::pair<std::string, std::string> SurfacePairName( VkFormat format, VkColorSpaceKHR space )
        {
            std::string f = format == VK_FORMAT_R16G16B16A16_SFLOAT ? "RGBA16F"
                            : format == VK_FORMAT_B8G8R8A8_UNORM    ? "BGRA8_UNORM"
                            : format == VK_FORMAT_A2B10G10R10_UNORM_PACK32
                                 ? "A2B10G10R10"
                                 : std::format( "VkFormat {}", static_cast<int>( format ) );
            std::string c = space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT ? "EXTENDED_SRGB_LINEAR"
                            : space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR     ? "SRGB_NONLINEAR"
                            : space == VK_COLOR_SPACE_HDR10_ST2084_EXT       ? "HDR10_ST2084"
                                 : std::format( "VkColorSpace {}", static_cast<int>( space ) );
            return { f, c };
        }

        // The bits per colour channel the final write into a back buffer of @p format quantises to: 0 for the
        // half-float scRGB surface (no quantisation the tonemap's dither has to hide), 10 for the 10:10:10:2
        // packings, 8 for every byte-per-channel surface.
        [[nodiscard]] uint32_t SurfaceQuantizationBits( VkFormat format )
        {
            switch ( format )
            {
                case VK_FORMAT_R16G16B16A16_SFLOAT:
                    return 0u;
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
                case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
                    return 10u;
                default:
                    return 8u;
            }
        }
    } // namespace

    Common::ResultStr<bool>
    VulkanSwapChain::GetImageFormatAndColorSpace( const std::shared_ptr<VulkanLogicalDevice>& device )
    {
        VkPhysicalDevice physicalDevice = device->GetPhysicalDevice()->GetVulkanPhysicalDevice();
        // Zero-initialised for the reason spelled out in VulkanContext::CreateVKInstance: the result of
        // the enumeration below is dropped, so the count must be defined even when it fails.
        uint32_t formatCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR( physicalDevice, m_Surface, &formatCount, nullptr );
        if ( !formatCount ) return Common::MakeError<bool>( "null format count" );

        std::vector<VkSurfaceFormatKHR> surfaceFormats( formatCount );
        vkGetPhysicalDeviceSurfaceFormatsKHR( physicalDevice, m_Surface, &formatCount, surfaceFormats.data() );

        if ( ( formatCount == 1 ) && ( surfaceFormats[0].format == VK_FORMAT_UNDEFINED ) )
        {
            m_ColorFormat = VK_FORMAT_B8G8R8A8_UNORM;
            m_ColorSpace  = surfaceFormats[0].colorSpace;
        }
        else
        {
            // THE OUTPUT (HDR-OUTPUT): Display.Output, accepted only from CapabilityCatalog::DisplayOutputs
            // (ResolveDisplayOutput) and only with the OS's luminance answer (QueryDisplayLuminance). A refused
            // HDR output is LOGGED and the swapchain builds SDR: the frame must reach the screen, and the
            // refusal names the setting; the published state says SDR, so nothing downstream pretends HDR.
            using Common::Scalability::DisplayOutput;
            const auto& catalog = EngineContext::GetInstance().GetCapabilities().Catalog;
            DESERT_VERIFY( Common::Scalability::CapabilityCatalog::Offers( catalog.DisplayOutputs,
                                                                           DisplayOutput::SDR_sRGB ),
                           "the catalog always offers SDR_sRGB" );
            Graphic::DisplayOutputState state; // SDR
            if ( m_Display.Output != DisplayOutput::SDR_sRGB )
            {
                const auto resolved = Common::Scalability::ResolveDisplayOutput( m_Display, catalog );
                const auto os       = Graphic::QueryDisplayLuminance( const_cast<GLFWwindow*>( m_Window ) );
                if ( !resolved.Error.empty() )
                {
                    LOG_ERROR( "[Display] {} — presenting SDR", resolved.Error );
                }
                else if ( !os )
                {
                    LOG_ERROR( "[Display] {} — presenting SDR", os.GetError() );
                }
                else if ( const auto hdr = Graphic::ResolveDisplayOutputState( resolved.Output, m_Display,
                                                                              os.GetValue() );
                          !hdr )
                {
                    LOG_ERROR( "[Display] {} — presenting SDR", hdr.GetError() );
                }
                else
                {
                    state = hdr.GetValue();
                    LOG_INFO( "[Display] OS: {} EDR headroom {:.3f} (potential {:.3f}, reference {:.3f})",
                              os.GetValue().Source, os.GetValue().EdrHeadroom, os.GetValue().PotentialHeadroom,
                              os.GetValue().ReferenceHeadroom );
                }
            }
            const bool            scRGB = state.Output == DisplayOutput::scRGB_Linear;
            const VkColorSpaceKHR wantSpace =
                 scRGB ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            // THE SDR BACK BUFFER IS 10-BIT WHEN THE SURFACE OFFERS IT (SDR-10BIT-DITHER; UE PF_A2B10G10R10,
            // r.HDR.Display.OutputDevice 0 on a 10-bit swapchain): the final write then quantises to 1/1023, four
            // times finer than BGRA8, so the sky's gradients and the shade under the grass stop stepping. The
            // tonemap's dither is sized to the chosen depth (DisplayOutputState::QuantizationBits). BGRA8 is the
            // fallback every surface offers; scRGB has its one half-float pair.
            const VkFormat sdrPreference[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM };
            const VkFormat hdrPreference[] = { VK_FORMAT_R16G16B16A16_SFLOAT };
            const std::span<const VkFormat> preference =
                 scRGB ? std::span<const VkFormat>( hdrPreference ) : std::span<const VkFormat>( sdrPreference );
            bool found = false;
            for ( const VkFormat wantFormat : preference )
            {
                for ( auto&& surfaceFormat : surfaceFormats )
                {
                    if ( surfaceFormat.format == wantFormat && surfaceFormat.colorSpace == wantSpace )
                    {
                        m_ColorFormat = surfaceFormat.format;
                        m_ColorSpace  = surfaceFormat.colorSpace;
                        found         = true;
                        break;
                    }
                }
                if ( found )
                    break;
            }
            if ( !found )
            {
                // The catalog listed the pair from this very surface; not finding it is an invariant break.
                DESERT_VERIFY( state.Output == DisplayOutput::SDR_sRGB, "the surface lost the {} pair",
                               Common::Scalability::DisplayOutputName( state.Output ) );
                state         = {};
                m_ColorFormat = surfaceFormats[0].format;
                m_ColorSpace  = surfaceFormats[0].colorSpace;
            }
            state.QuantizationBits = SurfaceQuantizationBits( m_ColorFormat );
            Graphic::PublishDisplayOutput( state );
            LOG_INFO( "[Display] output {}: format {} colour space {}; paper white {:.0f} nits, peak {:.0f} nits, "
                      "headroom {:.3f}; quantisation {} bit",
                      Common::Scalability::DisplayOutputName( state.Output ),
                      SurfacePairName( m_ColorFormat, m_ColorSpace ).first,
                      SurfacePairName( m_ColorFormat, m_ColorSpace ).second, state.PaperWhiteNits, state.PeakNits,
                      state.Headroom, state.QuantizationBits );
        }
        return BOOLSUCCESS;
    }

    Common::ResultStr<Graphic::AcquireStatus>
    VulkanSwapChain::AcquireNextImage( VkSemaphore presentCompleteSemaphore, uint32_t* imageIndex )
    {
        // "vkAcquireNextImageKHR(): Semaphore must not have any pending operations" is what this line
        // produced after the device died — a message that reads as OUR synchronisation defect and is
        // nothing of the sort. The acquire simply must not be issued.
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeError<Graphic::AcquireStatus>(
                 "the device is lost; refusing to acquire an image." );

        const auto vkLogicalDevice = m_LogicalDevice.lock();
        if ( !vkLogicalDevice ) DESERT_VERIFY( false );

        // SUBOPTIMAL IS AN IMAGE, NOT A FAILURE (see Engine/Graphic/SwapchainAcquire.hpp). It used to leave
        // through VK_RETURN_RESULT as an error, and the caller then rebuilt and acquired again on the
        // semaphore this call had already signalled -- the GPU timeout every editor launch died of.
        // A row of its own (FPS-CPU-2): under FIFO the acquire is where a vsync-bound frame waits.
        DESERT_PROFILE_WAIT( "Vulkan: AcquireNextImage" );
        const VkResult res =
             vkLogicalDevice->GetPresentationDispatch().vkAcquireNextImageKHR(
                  vkLogicalDevice->GetVulkanLogicalDevice(), m_SwapChain, UINT64_MAX, presentCompleteSemaphore,
                  VK_NULL_HANDLE, imageIndex );
        switch ( res )
        {
            case VK_SUCCESS:
                return Common::MakeSuccess( Graphic::AcquireStatus::Acquired );
            case VK_SUBOPTIMAL_KHR:
                return Common::MakeSuccess( Graphic::AcquireStatus::AcquiredSuboptimal );
            case VK_ERROR_OUT_OF_DATE_KHR:
                return Common::MakeSuccess( Graphic::AcquireStatus::OutOfDate );
            default:
                (void)NoteIfDeviceLost( res, "vkAcquireNextImageKHR", __FILE__, __LINE__ );
                return Common::MakeFormattedError<Graphic::AcquireStatus>( "vkAcquireNextImageKHR failed: {}",
                                                                           VkResultToString( res ) );
        }
    }

    bool VulkanSwapChain::HasDrawableSurfaceArea( const Graphic::ViewExtent& requested ) const
    {
        const auto vkLogicalDevice = m_LogicalDevice.lock();
        if ( !vkLogicalDevice )
            return false;

        VkSurfaceCapabilitiesKHR surfCaps{};
        // NOT VK_CHECK_RESULT: this is asked on the teardown-and-rebuild path, where a surface that has gone
        // away is a reason to skip the rebuild rather than to abort the process.
        const VkResult queried = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
             vkLogicalDevice->GetPhysicalDevice()->GetVulkanPhysicalDevice(), m_Surface, &surfCaps );
        if ( queried != VK_SUCCESS )
            return false;

        return Graphic::IsUsableViewExtent( Graphic::ResolveSurfaceExtent(
             Graphic::ViewExtent{ surfCaps.currentExtent.width, surfCaps.currentExtent.height }, requested ) );
    }

    void VulkanSwapChain::RequestRebuild( uint32_t width, uint32_t height )
    {
        m_RebuildRequest.Request( Graphic::SwapchainExtent{ width, height } );
    }

    void VulkanSwapChain::RequestRebuildAtCurrentSize()
    {
        m_RebuildRequest.RequestUnlessPending( Graphic::SwapchainExtent{ m_Width, m_Height } );
    }

    Common::ResultStr<bool> VulkanSwapChain::ApplyRequestedRebuild()
    {
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeError<bool>( "the device is lost; refusing to rebuild the swapchain." );

        return Graphic::RebuildAtFrameBoundary(
             m_RebuildRequest,
             [this]( const Graphic::SwapchainExtent extent ) -> Common::ResultStr<bool>
             {
                 if ( !HasDrawableSurfaceArea( Graphic::ViewExtent{ extent.Width, extent.Height } ) )
                     return Common::MakeSuccess( false );
                 return Rebuild( extent.Width, extent.Height );
             } );
    }

    Common::ResultStr<bool> VulkanSwapChain::Rebuild( uint32_t width, uint32_t height )
    {
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeError<bool>( "the device is lost; refusing to rebuild the swapchain." );

        const auto device = m_LogicalDevice.lock();
        if ( !device )
            DESERT_VERIFY( false );

        // ASKED BEFORE Release(), and the ORDER is the fix. Release() destroys every image, view, framebuffer
        // and the swapchain itself; CreateSwapChain then cannot replace them at a 0x0 extent, so a rebuild
        // attempted while the window is minimised left the swapchain torn down with nothing to rebuild it
        // from -- on top of the vmaCreateImage break that got there first. Nothing is released until the
        // surface is known to have area.
        if ( !HasDrawableSurfaceArea( Graphic::ViewExtent{ width, height } ) )
            return Common::MakeFormattedError<bool>(
                 "the window has no drawable area (the surface reports a zero extent, as a minimised window "
                 "does); refusing to release and rebuild the swapchain until it does." );

        // Release waits for the device to go idle, so nothing still reads the images being destroyed.
        Release();
        auto recreated = CreateSwapChain( device, &width, &height );
        if ( !recreated.IsSuccess() )
            return recreated;

        // NO LAYOUT TRANSITION OF THE NEW IMAGES HERE, and there used to be one: UNDEFINED -> PRESENT_SRC
        // on every image, submitted right after the rebuild. None of them is acquired at that point, and
        // touching a presentable image outside acquire..present is illegal ("performs a layout transition on
        // presentable VkImage, but the image has not been acquired", once per image). It was never needed:
        // the swapchain render pass starts from UNDEFINED and clears, so each image gets its layout inside
        // the frame that acquired it.
        return BOOLSUCCESS;
    }

    void VulkanSwapChain::Release()
    {
        const auto vkLogicalDevice = m_LogicalDevice.lock();
        if ( !vkLogicalDevice ) return;

        const auto& device = vkLogicalDevice->GetVulkanLogicalDevice();
        // Skipped on a lost device: there is no outstanding work to wait for, the call can only answer
        // VK_ERROR_DEVICE_LOST, and everything below it is a vkDestroy*, which the specification keeps
        // legal precisely so that a lost device can still be torn down.
        if ( Graphic::DeviceLost::AllowWork() )
            vkLogicalDevice->WaitIdle(); // under the queue lock (VK1)

        if ( m_SwapChain != VK_NULL_HANDLE )
        {
            for ( auto& view : m_SwapChainImages.ImagesView ) vkDestroyImageView( device, view, nullptr );
            m_BackBufferGraphTextures.clear();
            vkLogicalDevice->GetPresentationDispatch().vkDestroySwapchainKHR( device, m_SwapChain, nullptr );
            m_SwapChain = VK_NULL_HANDLE;
        }

        // A CAPTURE RECORDED AND NEVER COLLECTED IS AN OWNED ALLOCATION WITH NO OWNER LEFT TO COLLECT IT.
        // `m_CaptureAllocation` is one of the two raw pointers in this class that genuinely OWN what they
        // point at (a VMA handle, which has no C++ destructor), and the only release path was inside
        // TakeCapturedFrameRGBA8 — so a capture recorded on the frame that then RESIZED the window, or one
        // recorded on the last frame before shutdown, kept a full frame of GPU_TO_CPU memory until the
        // process ended. Release() runs on both of those paths; TakeCapturedFrameRGBA8 runs on neither.
        // Found by the pointer-ownership census (Desert/Tests/Engine/PointerOwnership) asking who was
        // obliged to destroy it. A8.
        DiscardFrameCapture();

        m_CompositeFramebuffer = nullptr;
    }

    void VulkanSwapChain::DiscardFrameCapture()
    {
        if ( m_CaptureStaging == VK_NULL_HANDLE )
            return;
        // Late-teardown hazard (as VulkanFramebuffer::Release): with no renderer context there is
        // no allocator to reach, and the device's own destruction takes the buffer with it.
        const auto ctx = EngineContext::GetInstance().GetRendererContext();
        if ( ctx )
            SP_CAST( VulkanContext, ctx )
                 ->GetVulkanAllocator()
                 ->RT_DestroyBuffer( m_CaptureStaging, static_cast<VmaAllocation>( m_CaptureAllocation ) );
        m_CaptureStaging    = VK_NULL_HANDLE;
        m_CaptureAllocation = nullptr;
        m_CaptureWidth      = 0;
        m_CaptureHeight     = 0;
    }

    Common::BoolResultStr VulkanSwapChain::ImportBackBuffer( ::Desert::Graphic::RDG::ExternalTexture& into )
    {
        // Only the image this frame holds (VulkanRendererAPI::ImportBackBuffer acquires it late, right before
        // this): the index of a frame that held none is the PREVIOUS frame's, already presented and given back.
        if ( !m_Output->HasAcquiredImage() )
            return Common::MakeError( "ImportBackBuffer: this frame holds no acquired swapchain image" );
        const uint32_t index = GetCurrentBufferIndex();
        if ( index >= m_SwapChainImages.Images.size() || index >= m_BackBufferGraphTextures.size() )
            return Common::MakeError( std::format( "ImportBackBuffer: image index {} of a {}-image swapchain",
                                                   index, m_SwapChainImages.Images.size() ) );

        ::Desert::Graphic::RDG::TextureDesc desc;
        desc.Size.Width  = m_Width;
        desc.Size.Height = m_Height;
        desc.Size.Depth  = 1;
        // The composite framebuffer's format (CreateCompositeFramebuffer): the pipelines that draw into the back
        // buffer are built against it.
        desc.Format = BackBufferFormat();

        if ( !m_BackBufferGraphTextures[index] )
        {
            VkDevice device = SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )
                                   ->GetVulkanLogicalDevice();
            m_BackBufferGraphTextures[index] =
                 VulkanRdgTexture::Wrap( device, m_SwapChainImages.Images[index], m_ColorFormat, desc );
        }

        into.Desc = desc;
        // Acquired, not untouched: the transition out of Undefined must chain with the acquire wait
        // (RDGAccess.hpp).
        into.SubresourceStates.assign( desc.SubresourceCount(), ::Desert::Graphic::RDG::kPresentAcquiredState );
        into.Physical     = m_BackBufferGraphTextures[index];
        into.RecordStates = {};
        return BOOLSUCCESS;
    }

    uint32_t VulkanSwapChain::GetCurrentBufferIndex() const
    {
        return m_Output->GetImageIndex();
    }
    void VulkanSwapChain::Present()
    {
        m_Output->Present();
    }

    namespace
    {
        /// The surface layout, in the pack's vocabulary. A format this does not know is REFUSED by the
        /// caller rather than guessed at: guessing wrong exchanges red and blue, and the result reads as a
        /// rendering defect rather than as a capture defect.
        [[nodiscard]] bool SurfaceLayout( VkFormat format, Graphic::PackedPixelSource& out )
        {
            switch ( format )
            {
                case VK_FORMAT_B8G8R8A8_UNORM:
                case VK_FORMAT_B8G8R8A8_SRGB:
                    out = Graphic::PackedPixelSource::BGRA8;
                    return true;
                case VK_FORMAT_R8G8B8A8_UNORM:
                case VK_FORMAT_R8G8B8A8_SRGB:
                    out = Graphic::PackedPixelSource::RGBA8;
                    return true;
                case VK_FORMAT_R16G16B16A16_SFLOAT: // scRGB (HDR-OUTPUT): packed to its SDR rendition
                    out = Graphic::PackedPixelSource::RGBA16F_ScRGB;
                    return true;
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32: // the 10-bit SDR back buffer (SDR-10BIT-DITHER)
                    out = Graphic::PackedPixelSource::A2B10G10R10;
                    return true;
                default:
                    return false;
            }
        }
    } // namespace

    Common::ResultStr<Graphic::PackedPixelSource> VulkanSwapChain::CapturePixelSource() const
    {
        Graphic::PackedPixelSource source{};
        if ( !SupportsFrameReadback() )
            return Common::MakeError<Graphic::PackedPixelSource>(
                 "the surface was created without TRANSFER_SRC; a presented image cannot be copied off it." );
        if ( !SurfaceLayout( m_ColorFormat, source ) )
            return Common::MakeFormattedError<Graphic::PackedPixelSource>(
                 "the surface format {} has no readback layout.", static_cast<int>( m_ColorFormat ) );
        return Common::MakeSuccess( source );
    }

    void VulkanSwapChain::SetHeldByPresenter( const bool held ) noexcept
    {
        m_HeldByPresenter.store( held, std::memory_order_release );
    }

    Common::ResultStr<Graphic::AcquireStatus> VulkanSwapChain::AcquireForPresenter( VkSemaphore imageAcquired,
                                                                                    uint32_t&   imageIndex )
    {
        return m_Output->AcquireForPresenter( imageAcquired, imageIndex );
    }

    Common::BoolResultStr VulkanSwapChain::PresentForPresenter( const uint32_t imageIndex,
                                                                VkSemaphore    renderComplete )
    {
        return m_Output->PresentForPresenter( imageIndex, renderComplete );
    }

    Common::ResultStr<bool> VulkanSwapChain::ApplyRebuildForPresenter()
    {
        return m_Output->ApplyPresenterRebuild();
    }

// ── THE FRAME CAPTURE'S BODIES, AND WHY ONLY THE BODIES ─────────────────────────────────────────────
//
// These two functions ARE the screenshot machinery: a blit of the presented image into a GPU_TO_CPU
// staging buffer, a device wait, a map and a repack. Roughly 150 lines that exist so a developer can
// photograph a frame, and their only two callers are the editor's `shot.window` and the runtime's
// `--shot` — neither of which is in a shipping build.
//
// WHAT IS NOT CUT, AND THAT IS DELIBERATE. `SupportsFrameReadback()` and the usage flags the swapchain
// images are created with stay exactly as they are in every configuration. Taking
// VK_IMAGE_USAGE_TRANSFER_SRC_BIT off the shipping swapchain would change how the swapchain is CREATED,
// which is a change to the picture's own path — and a boundary that changes the picture is not a
// boundary, it is a second renderer nobody verified. That flag is a task with an argument of its own.
#if DESERT_DEV_INSTRUMENTS

    Common::BoolResultStr VulkanSwapChain::RecordFrameCapture()
    {
        // EVERY refusal below is named, and none of them falls back to another image. The caller asked for
        // a picture of the editor; a picture of something else carrying that name is the failure this whole
        // path exists to make impossible.
        if ( !Graphic::DeviceLost::AllowWork() )
        {
            return Common::MakeError<bool>(
                 "the device is lost, so there is no frame to photograph and no queue to copy it with. The "
                 "editor is shutting down; see the [DeviceLost] line above." );
        }

        if ( !m_SupportsFrameReadback )
        {
            return Common::MakeError<bool>(
                 "the surface was created without TRANSFER_SRC, so a presented frame cannot be copied off "
                 "the device on this driver. Refusing rather than substituting the scene image, which holds "
                 "no interface at all." );
        }

        if ( HasPendingFrameCapture() )
        {
            return Common::MakeError<bool>(
                 "a frame capture is already recorded and not yet collected; one at a time." );
        }

        Graphic::PackedPixelSource source{};
        if ( !SurfaceLayout( m_ColorFormat, source ) )
        {
            return Common::MakeFormattedError<bool>(
                 "the surface format is {}, which this readback does not know how to pack. Refusing rather "
                 "than reinterpreting the bytes as a layout they are not in.",
                 static_cast<int>( m_ColorFormat ) );
        }

        // The acquire is late (at the back-buffer import), so a frame whose present graph has not run yet - the
        // editor's interface graph is a render-task job, and its capture is a job queued behind it
        // (ViewportCapture::RecordWindowCapture) - holds no image, and the index left over names the previous
        // frame's, already given back by its present.
        if ( !m_Output->HasAcquiredImage() )
            return Common::MakeError<bool>(
                 "this frame holds no acquired swapchain image (its present graph has not imported the back "
                 "buffer yet - the copy must be recorded behind that graph, in the frame's job order - did not "
                 "import it, or the acquire was out of date); there is nothing to copy." );
        const uint32_t imageIndex = m_Output->GetImageIndex();
        if ( imageIndex >= m_SwapChainImages.Images.size() )
        {
            return Common::MakeFormattedError<bool>(
                 "no swapchain image is acquired (index {} of {}); there is nothing to copy.", imageIndex,
                 m_SwapChainImages.Images.size() );
        }

        const uint32_t w = m_Width;
        const uint32_t h = m_Height;
        if ( w == 0u || h == 0u )
            return Common::MakeError<bool>( "the window is zero-sized; there is no frame to capture." );

        // The frame's CURRENT command buffer (its tail): the frame is split at every graph, and the present graph
        // re-armed it. None when the frame's begin failed or the graph could not re-arm it (the back buffer is
        // imported, and so acquired, before the graph records): refused by name rather than recorded into nothing.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast) - this file is the Vulkan backend.
        VkCommandBuffer cmd = static_cast<VulkanRendererAPI&>( *Renderer::GetInstance().GetRendererAPI() )
                                   .GetCurrentCommandBuffer();
        if ( cmd == VK_NULL_HANDLE )
            return Common::MakeError<bool>(
                 "the frame has no open command buffer to record the copy into (its begin failed, or its present "
                 "graph could not re-arm one; see the [Renderer] line above); there is nothing to copy with." );

        auto* allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                               ->GetVulkanAllocator()
                               .get();

        const std::size_t stagingSize = static_cast<std::size_t>( w ) * h * Graphic::BytesPerPixel( source );

        VkBuffer           staging = VK_NULL_HANDLE;
        VkBufferCreateInfo bInfo   = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size  = stagingSize,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        const auto         allocated =
             allocator->RT_AllocateBuffer( "PresentedFrameCapture", bInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, staging );
        if ( !allocated.IsSuccess() )
            return Common::MakeFormattedError<bool>( "capture staging buffer: {}", allocated.GetError() );

        // RECORDED INTO THE FRAME'S OWN COMMAND BUFFER, which is the whole point of this being two calls.
        // Here the image is between its acquire and its present and is legitimately ours to read; after the
        // present it belongs to the presentation engine, and copying out of it there is a spec violation
        // that MoltenVK tolerates silently — the picture comes out correct and only the validation layer
        // ever mentions it. ("vkQueueSubmit(): performs a layout transition on presentable VkImage, but the
        // image has not been acquired from VkSwapchainKHR." Measured, on the first capture this took.)
        VkImage image = m_SwapChainImages.Images[imageIndex];

        // The render pass left the image in PRESENT_SRC, and it must be put back: the present that follows
        // this submit expects to find it there.
        Utils::InsertImageMemoryBarrier( cmd, image, m_ColorFormat, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );

        VkBufferImageCopy copy = {
             .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
             .imageExtent      = { w, h, 1 } };
        vkCmdCopyImageToBuffer( cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy );

        Utils::InsertImageMemoryBarrier( cmd, image, m_ColorFormat, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR );

        m_CaptureStaging    = staging;
        m_CaptureAllocation = allocated.GetValue();
        m_CaptureWidth      = w;
        m_CaptureHeight     = h;
        return Common::MakeSuccess( true );
    }

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::TakeCapturedFrameRGBA8( uint32_t& outWidth,
                                                                                     uint32_t& outHeight )
    {
        auto detached = DetachCapturedFrame();
        if ( !detached )
            return Common::MakeError<std::vector<uint8_t>>( detached.GetError() );
        CapturedStaging staging = detached.GetValue();
        auto            raw     = ReadCapturedStaging( staging );
        ReleaseCapturedStaging( staging );
        if ( !raw )
            return Common::MakeError<std::vector<uint8_t>>( raw.GetError() );
        auto packed = PackCapturedFrame( raw.GetValue() );
        if ( packed )
        {
            outWidth  = raw.GetValue().Width;
            outHeight = raw.GetValue().Height;
        }
        return packed;
    }

    Common::ResultStr<CapturedFrameTicket> VulkanSwapChain::TakeCapturedFrameTicket()
    {
        auto detached = DetachCapturedFrame();
        if ( !detached )
            return Common::MakeError<CapturedFrameTicket>( detached.GetError() );
        const CapturedStaging& staging = detached.GetValue();
        const std::scoped_lock lock( m_TicketLock );
        CapturedFrameTicket    ticket{ .Id = m_NextTicket++, .Width = staging.Width, .Height = staging.Height };
        m_Tickets.emplace( ticket.Id, staging );
        return Common::MakeSuccess( ticket );
    }

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::ResolveCapturedFrame( const CapturedFrameTicket& ticket )
    {
        CapturedStaging staging;
        {
            const std::scoped_lock lock( m_TicketLock );
            const auto             held = m_Tickets.find( ticket.Id );
            if ( held == m_Tickets.end() )
                return Common::MakeFormattedError<std::vector<uint8_t>>(
                     "capture ticket {} is not held by the swap chain (released or never taken).", ticket.Id );
            staging = held->second; // the handles; the buffer stays the ticket's until ReleaseCapturedFrame
        }
        const auto raw = ReadCapturedStaging( staging );
        if ( !raw )
            return Common::MakeError<std::vector<uint8_t>>( raw.GetError() );
        return PackCapturedFrame( raw.GetValue() );
    }

    void VulkanSwapChain::ReleaseCapturedFrame( const CapturedFrameTicket& ticket )
    {
        CapturedStaging staging;
        {
            const std::scoped_lock lock( m_TicketLock );
            const auto             held = m_Tickets.find( ticket.Id );
            if ( held == m_Tickets.end() )
                return;
            staging = held->second;
            m_Tickets.erase( held );
        }
        ReleaseCapturedStaging( staging );
    }

    Common::ResultStr<VulkanSwapChain::CapturedStaging> VulkanSwapChain::DetachCapturedFrame()
    {
        if ( !HasPendingFrameCapture() )
            return Common::MakeError<CapturedStaging>( "no frame capture was recorded for this frame." );

        CapturedStaging staging{ .Buffer     = m_CaptureStaging,
                                 .Allocation = m_CaptureAllocation,
                                 .Width      = m_CaptureWidth,
                                 .Height     = m_CaptureHeight };
        m_CaptureStaging    = VK_NULL_HANDLE;
        m_CaptureAllocation = nullptr;
        if ( !SurfaceLayout( m_ColorFormat, staging.Source ) )
        {
            ReleaseCapturedStaging( staging );
            return Common::MakeError<CapturedStaging>(
                 "the surface format changed between recording and collecting." );
        }

        // WQH p3: NO DEVICE IDLE ON THE FRAME (126-282 ms of the shot's frame). The copy rides the frame's command
        // buffer, already handed to the submit thread (RenderTask::Join); an empty submit carrying a fence of its
        // own, queued behind it IN QUEUE ORDER, is signalled once everything submitted before it has completed
        // (vkQueueSubmit with submitCount 0). The reader waits that fence off the frame - UE's
        // FRHIGPUTextureReadback: the copy is enqueued with a fence and read once IsReady.
        const auto device = m_LogicalDevice.lock();
        if ( !device )
        {
            ReleaseCapturedStaging( staging );
            return Common::MakeError<CapturedStaging>( "the logical device is gone; the capture cannot be fenced." );
        }
        const VkDevice          vkDevice = device->GetVulkanLogicalDevice();
        const VkFenceCreateInfo fenceInfo{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr, .flags = 0 };
        VkFence                 fence   = VK_NULL_HANDLE;
        if ( const VkResult created = vkCreateFence( vkDevice, &fenceInfo, nullptr, &fence ); created != VK_SUCCESS )
        {
            ReleaseCapturedStaging( staging );
            return Common::MakeFormattedError<CapturedStaging>( "vkCreateFence for the capture failed: {}",
                                                                VkResultToString( created ) );
        }
        staging.Device       = vkDevice;
        staging.Ready        = fence;
        const VkQueue  queue = device->GetGraphicsQueue();
        const VkResult submitted =
             VulkanFrameLoop::SubmitOrdered( [&device, queue, fence]() -> VkResult
                                             { return device->SubmitToQueue( queue, 0, nullptr, fence ); } );
        if ( submitted != VK_SUCCESS )
        {
            (void)NoteIfDeviceLost( submitted, "vkQueueSubmit", __FILE__, __LINE__ );
            ReleaseCapturedStaging( staging );
            return Common::MakeFormattedError<CapturedStaging>( "the capture's fence submit failed: {}",
                                                                VkResultToString( submitted ) );
        }
        return Common::MakeSuccess( staging );
    }

    Common::ResultStr<VulkanSwapChain::CapturedFrame>
    VulkanSwapChain::ReadCapturedStaging( const CapturedStaging& staging )
    {
        auto* allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                               ->GetVulkanAllocator()
                               .get();

        CapturedFrame     frame{ .Width = staging.Width, .Height = staging.Height, .Source = staging.Source };
        const std::size_t pixels    = static_cast<std::size_t>( frame.Width ) * frame.Height;
        const std::size_t stagingSz = pixels * Graphic::BytesPerPixel( frame.Source );

        if ( staging.Ready != VK_NULL_HANDLE )
        {
            // Off the frame (the shot's worker): the copy has landed once the detach's fence is signalled.
            const VkResult waited = vkWaitForFences( staging.Device, 1, &staging.Ready, VK_TRUE, UINT64_MAX );
            if ( waited != VK_SUCCESS )
            {
                (void)NoteIfDeviceLost( waited, "vkWaitForFences", __FILE__, __LINE__ );
                return Common::MakeFormattedError<CapturedFrame>( "waiting the capture's fence failed: {}",
                                                                  VkResultToString( waited ) );
            }
        }
        frame.Raw.resize( stagingSz );
        MappedMemory readback = allocator->MapMemory( static_cast<VmaAllocation>( staging.Allocation ) );
        const auto   read     = readback.ReadInto( frame.Raw.data(), stagingSz );
        readback.Unmap();
        if ( !read.IsSuccess() )
            return Common::MakeFormattedError<CapturedFrame>( "the capture staging buffer: {}", read.GetError() );
        return Common::MakeSuccess( std::move( frame ) );
    }

    void VulkanSwapChain::ReleaseCapturedStaging( CapturedStaging& staging )
    {
        if ( staging.Ready != VK_NULL_HANDLE )
        {
            // Nothing waits it any more (the reader is done or never ran); a fence still pending is waited first,
            // since destroying one a queue submission refers to is undefined.
            (void)vkWaitForFences( staging.Device, 1, &staging.Ready, VK_TRUE, UINT64_MAX );
            vkDestroyFence( staging.Device, staging.Ready, nullptr );
            staging.Ready  = VK_NULL_HANDLE;
            staging.Device = VK_NULL_HANDLE;
        }
        if ( staging.Buffer == VK_NULL_HANDLE )
            return;
        auto* allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                               ->GetVulkanAllocator()
                               .get();
        allocator->RT_DestroyBuffer( staging.Buffer, static_cast<VmaAllocation>( staging.Allocation ) );
        staging.Buffer     = VK_NULL_HANDLE;
        staging.Allocation = nullptr;
    }

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::PackCapturedFrame( const CapturedFrame& frame )
    {
        using Bytes = std::vector<uint8_t>;

        const std::size_t pixels = static_cast<std::size_t>( frame.Width ) * frame.Height;
        if ( frame.Source == Graphic::PackedPixelSource::RGBA16F_ScRGB )
        {
            // The brightest value the swapchain held, in paper-white units. On a capture frame the editor draws
            // the SDR rendition (Graphic::SdrCaptureRenditionRequested; <= 1); the HDR peak of the same frame is
            // the tonemap's HDR rendition's ("[Display] HDR rendition of the captured frame"). Above 1 here
            // means a capture whose requester never asked for the rendition: the PNG clips those highlights.
            const Graphic::ScRGBPeak peak = Graphic::FindScRGBPeak( frame.Raw.data(), frame.Raw.size(), pixels );
            LOG_INFO( "[Display] capture of the scRGB swapchain (SDR rendition {}): peak {:.3f} x paper white "
                      "({:.0f} nits) at "
                      "pixel ({}, {}) of {}x{}",
                      Graphic::SdrCaptureRenditionRequested() ? "requested" : "NOT requested", peak.Value,
                      peak.Value * Graphic::CurrentDisplayOutput().PaperWhiteNits, peak.Pixel % frame.Width,
                      peak.Pixel / frame.Width, frame.Width, frame.Height );
        }
        Bytes out = Graphic::PackToRGBA8( frame.Raw.data(), frame.Raw.size(), pixels, frame.Source );
        if ( out.size() != pixels * 4u )
        {
            return Common::MakeFormattedError<Bytes>( "the capture packed to {} bytes, expected {}x{}x4 = {}.",
                                                      out.size(), frame.Width, frame.Height, pixels * 4u );
        }

        // ALPHA IS FORCED OPAQUE, and that is a statement about the source rather than a cosmetic touch.
        // The swapchain is created with VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, so nothing in the pipeline is
        // obliged to leave anything meaningful in the alpha channel of a presented image. Written straight
        // out, a zero there produces a PNG that is entirely transparent — a capture that looks blank in
        // every viewer and reads as "the editor drew nothing".
        for ( std::size_t i = 0; i < pixels; ++i )
            out[i * 4u + 3u] = 255u;
        return Common::MakeSuccess( std::move( out ) );
    }

#else

    // The overrides still exist, because the base class declares them pure virtual for a host that must
    // not know about Vulkan (SwapChain.hpp). They REFUSE, with the reason, rather than returning an empty
    // buffer: an empty success here is a blank PNG, and this project has already spent a day on the fact
    // that two blank PNGs are byte-identical and a diff over them reports "no change".
    Common::BoolResultStr VulkanSwapChain::RecordFrameCapture()
    {
        return Common::MakeError( "frame capture is not compiled into a Shipping build." );
    }

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::TakeCapturedFrameRGBA8( uint32_t&, uint32_t& )
    {
        return Common::MakeError<std::vector<uint8_t>>( "frame capture is not compiled into a Shipping build." );
    }

    Common::ResultStr<VulkanSwapChain::CapturedStaging> VulkanSwapChain::DetachCapturedFrame()
    {
        return Common::MakeError<CapturedStaging>( "frame capture is not compiled into a Shipping build." );
    }

    Common::ResultStr<VulkanSwapChain::CapturedFrame> VulkanSwapChain::ReadCapturedStaging( const CapturedStaging& )
    {
        return Common::MakeError<CapturedFrame>( "frame capture is not compiled into a Shipping build." );
    }

    void VulkanSwapChain::ReleaseCapturedStaging( CapturedStaging& ) {}

    Common::ResultStr<CapturedFrameTicket> VulkanSwapChain::TakeCapturedFrameTicket()
    {
        return Common::MakeError<CapturedFrameTicket>( "frame capture is not compiled into a Shipping build." );
    }

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::ResolveCapturedFrame( const CapturedFrameTicket& )
    {
        return Common::MakeError<std::vector<uint8_t>>( "frame capture is not compiled into a Shipping build." );
    }

    // No ticket is ever handed out without the capture, so there is none to release.
    void VulkanSwapChain::ReleaseCapturedFrame( const CapturedFrameTicket& ) {}

    Common::ResultStr<std::vector<uint8_t>> VulkanSwapChain::PackCapturedFrame( const CapturedFrame& )
    {
        return Common::MakeError<std::vector<uint8_t>>( "frame capture is not compiled into a Shipping build." );
    }

#endif // DESERT_DEV_INSTRUMENTS

} // namespace Desert::Graphic::API::Vulkan

namespace Desert::Graphic
{
    Common::BoolResultStr CreateSwapChainSurface( SwapChain& swapChain, const Engine::Device& device )
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast) - the Vulkan backend's definition.
        auto& vkSwapChain = static_cast<API::Vulkan::VulkanSwapChain&>( swapChain );
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        return vkSwapChain.InitSurface( static_cast<const API::Vulkan::VulkanLogicalDevice&>( device ) );
    }
} // namespace Desert::Graphic
