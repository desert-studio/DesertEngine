#include <Engine/Graphic/API/Vulkan/VulkanContext.hpp>
#include <Engine/Graphic/API/Vulkan/DeviceCaps.hpp>
#include <vk-bootstrap/VkBootstrap.h>
#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDevice.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDeviceExtensions.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/CommandBufferAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUploadRing.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanSwapChain.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanPipeline.hpp>
#include <Engine/Graphic/DeviceLost.hpp>
#include <Engine/Graphic/ViewResources.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/RenderTask.hpp>

#include <Common/Utilities/FileSystem.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <iterator>
#include <string_view>

namespace Desert::Graphic::API::Vulkan
{
#if defined( DESERT_PLATFORM_MACOS )
    namespace
    {
#define DESERT_VK_STRINGIFY_( x ) #x
#define DESERT_VK_STRINGIFY( x ) DESERT_VK_STRINGIFY_( x )

        // THE PROCESS FINDS ITS OWN VULKAN DRIVER (UE: the Mac RHI ships MoltenVK inside the .app and needs
        // nothing from the shell). The loader only knows the driver through a manifest (MoltenVK_icd.json),
        // and on macOS none of the places it searches by itself is where a bundle or a Homebrew install puts
        // one — which is why every start used to go through a script exporting VK_ICD_FILENAMES, and why an
        // Editor started directly (IDE, Finder, `cd /`) had no GPU. The manifest is chosen HERE, before the
        // first loader call, from the executable's own position:
        //   1. the bundle's  <App>.app/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json (GamePackager's
        //      BundleVulkan writes it there, the loader's standard bundle location);
        //   2. beside the executable: <exe dir>/vulkan/icd.d/MoltenVK_icd.json (a plain-folder drop);
        //   3. the development machine's manifest the build was configured against (the configure step
        //      records the Homebrew path as DESERT_MOLTENVK_ICD, cmake/DesertWorkspace.cmake).
        // An explicit VK_DRIVER_FILES / VK_ICD_FILENAMES is the loader's own documented override and is left
        // standing. None found is a refusal naming every place looked at, not a start without a GPU.
        Common::ResultStr<std::filesystem::path> SelectDriverManifest()
        {
            for ( const char* variable : { "VK_DRIVER_FILES", "VK_ICD_FILENAMES" } )
                // NOLINTNEXTLINE(concurrency-mt-unsafe): read at device creation, before any worker thread exists
                if ( const char* set = std::getenv( variable ); set != nullptr && *set != '\0' )
                    return Common::MakeSuccess( std::filesystem::path( set ) );

            const std::filesystem::path        exeDir = Common::Utils::FileSystem::ExecutablePath().parent_path();
            std::vector<std::filesystem::path> candidates = {
                 ( exeDir / ".." / "Resources" / "vulkan" / "icd.d" / "MoltenVK_icd.json" ).lexically_normal(),
                 exeDir / "vulkan" / "icd.d" / "MoltenVK_icd.json",
            };
#if defined( DESERT_MOLTENVK_ICD )
            candidates.emplace_back( DESERT_VK_STRINGIFY( DESERT_MOLTENVK_ICD ) );
#endif
            std::string looked;
            for ( const std::filesystem::path& manifest : candidates )
            {
                std::error_code ec;
                if ( std::filesystem::is_regular_file( manifest, ec ) )
                {
                    // NOLINTNEXTLINE(concurrency-mt-unsafe): written at device creation, before any worker thread
                    ::setenv( "VK_DRIVER_FILES", manifest.c_str(), 1 );
                    return Common::MakeSuccess( manifest );
                }
                std::format_to( std::back_inserter( looked ), "\n    {}", manifest.string() );
            }
            return Common::MakeFormattedError<std::filesystem::path>(
                 "no MoltenVK driver manifest (MoltenVK_icd.json) was found; looked at:{}\n  A packaged game "
                 "carries it in its bundle; a development build records Homebrew's (brew install molten-vk, "
                 "then re-run cmake --preset macos-clang-ninja).",
                 looked );
        }
#undef DESERT_VK_STRINGIFY
#undef DESERT_VK_STRINGIFY_
    } // namespace
#endif
    static VKAPI_ATTR VkBool32 VKAPI_CALL VulkanDebugReportCallback( VkDebugReportFlagsEXT      flags,
                                                                     VkDebugReportObjectTypeEXT objectType,
                                                                     uint64_t object, size_t location,
                                                                     int32_t messageCode, const char* pLayerPrefix,
                                                                     const char* pMessage, void* pUserData )
    {
        (void)flags;
        (void)object;
        (void)location;
        (void)messageCode;
        (void)pUserData;
        (void)pLayerPrefix; // Unused arguments

        // THE DRIVER SAYS IT HERE FIRST, AND EARLIER THAN ANY RETURN CODE DOES. A submit executes
        // asynchronously, so MoltenVK learns the device is gone while the engine is between calls and has
        // nothing to check; the way it tells us is this callback:
        //   "VK_ERROR_OUT_OF_DEVICE_MEMORY: Lost VkDevice after MTLCommandBuffer ... execution failed"
        // Latching on it moves the discovery to the very first line of the incident instead of the second.
        //
        // MATCHING ON DRIVER TEXT IS FRAGILE, AND THAT IS ACCEPTABLE HERE ONLY BECAUSE IT IS ADDITIVE:
        // every return-code path latches too, so if a driver update reworded this the behaviour degrades
        // to what the return codes already give — one call later, not broken. It also only exists in a
        // build with validation on; Release has no callback installed at all.
        if ( pMessage != nullptr )
        {
            const std::string_view message( pMessage );
            if ( message.find( "Lost VkDevice" ) != std::string_view::npos ||
                 message.find( "VK_ERROR_DEVICE_LOST" ) != std::string_view::npos )
            {
                (void)Graphic::DeviceLost::Report( "the Vulkan driver's own debug callback", message );
                return VK_FALSE;
            }
        }

        // EVERY MESSAGE AFTER THE LATCH IS A CONSEQUENCE, and printing it at WARN alongside the real cause
        // is exactly how "pFences[0] is in use" came to look like a synchronisation defect of ours. It is
        // still printed — nothing is hidden — but marked as what it is and dropped to TRACE, so the one
        // explanation stays the loudest thing in the log.
        if ( Graphic::DeviceLost::IsLost() )
        {
            LOG_TRACE( "VulkanDebugCallback (consequence of the lost device, not a defect):\n  Message: {0}",
                       pMessage != nullptr ? pMessage : "" );
            return VK_FALSE;
        }

        // A create-time fault arrives before the object has a debug name: name the pipeline being created.
        const std::string_view creating = PipelineBeingCreatedOnThisThread();
        if ( !creating.empty() )
        {
            LOG_WARN( "VulkanDebugCallback:\n  Object Type: {0}\n  While creating pipeline: '{1}'\n  Message: {2}",
                      (int)objectType, creating, pMessage != nullptr ? pMessage : "" );
        }
        else
        {
            LOG_WARN( "VulkanDebugCallback:\n  Object Type: {0}\n  Message: {1}", (int)objectType, pMessage );
        }
        return VK_FALSE;
    }

    // OPT-IN, AS IN UE (-vulkandebug / r.Vulkan.EnableValidation): the Khronos layer with synchronization
    // validation tracks every buffer, descriptor and access range, and on the Bistro street that was
    // 2.75 million host allocations, 1.36 GB of the Debug editor's 6 GB (heap -s, BISTRO-LOOK p10) - the
    // editor died at its memory cap before its first frame. Asked for with DESERT_VULKAN_VALIDATION=1.
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once at static initialisation, before any thread exists
    static const bool s_DebugValidation = []
    {
        const char* value = std::getenv( "DESERT_VULKAN_VALIDATION" );
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();

    VulkanContext::VulkanContext( const std::shared_ptr<Window>& window ) : m_Window( window )
    {
        // A constructor cannot return a result, and there is no partially-working VulkanContext: with no
        // instance every device, surface and swapchain below dereferences null, so the process dies a few
        // frames later somewhere that says nothing about the cause. DESERT_VERIFY names the cause and
        // aborts in both configurations — the same instrument the line below already uses for the
        // adjacent precondition, and the one this file's own `glfwVulkanSupported()` check picked.
        const auto instance = CreateVKInstance();
        DESERT_VERIFY( instance.IsSuccess(), "Vulkan instance could not be created: {}", instance.GetError() );
    }

    namespace
    {
        // Held for the process: device selection (DeviceCapsProbe) is built from it, and it is what
        // VulkanContext::GetVulkanInstance() hands out.
        vkb::Instance s_BootstrapInstance;
    } // namespace

    const vkb::Instance& VulkanContext::GetBootstrapInstance()
    {
        return s_BootstrapInstance;
    }

    Common::ResultStr<VkResult> VulkanContext::CreateVKInstance()
    {
        LOG_TRACE( "VulkanRenderingContext::CreateVKInstance()" );
#if defined( DESERT_PLATFORM_MACOS )
        // Before the first loader call (glfwVulkanSupported enumerates the drivers).
        const auto manifest = SelectDriverManifest();
        if ( !manifest )
            return Common::MakeFormattedError<VkResult>( "[Vulkan] {}", manifest.GetError() );
        LOG_INFO( "[Vulkan] driver manifest: {}", manifest.GetValue().string() );
#endif
        DESERT_VERIFY( glfwVulkanSupported(), "GLFW must support Vulkan API" );

        // vk-bootstrap adds what every windowed instance needs: VK_KHR_surface and the platform surface
        // (win32 / metal), VK_KHR_portability_enumeration plus its create flag where the loader offers it
        // (MoltenVK). The loader is linked, so its vkGetInstanceProcAddr is handed over instead of letting
        // vk-bootstrap dlopen a second copy.
        //
        // API VERSION: 1.3 is what the engine is written against and what the instance advertises; the
        // instance itself only has to be kMinimumDeviceApiVersion (1.2). A device older than 1.3 is still
        // driven at its own version — VMA and routing use min(device, 1.3), see DeviceCaps.
        vkb::InstanceBuilder builder( vkGetInstanceProcAddr );
        builder.set_app_name( "Desert Engine" )
             .set_engine_name( "Desert Engine" )
             .require_api_version( kMaximumApiVersion )
             .set_minimum_instance_version( kMinimumDeviceApiVersion );

        bool validationRequested = false;
        if ( s_DebugValidation )
        {
            const auto system = vkb::SystemInfo::get_system_info( vkGetInstanceProcAddr );
            validationRequested = system && system.value().validation_layers_available;
            if ( validationRequested )
            {
                builder.request_validation_layers( true );
                // Synchronization validation (RDG2): the render graph derives every barrier, and a missing
                // or too-weak one shows up as nothing but an intermittent wrong picture unless the layer
                // checks hazards. VK_EXT_validation_features is provided by the layer itself.
                builder.add_validation_feature_enable(
                     VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT );
            }
            else
                LOG_ERROR( "Validation layer VK_LAYER_KHRONOS_validation not present, validation is disabled" );
            builder.enable_extension( VK_EXT_DEBUG_REPORT_EXTENSION_NAME );
        }

        // DEBUG LABELS ALWAYS, AS IN UE (debug markers on in every non-shipping build): without
        // VK_EXT_debug_utils the render graph's pass labels and object names reach no tool, and an Nsight or
        // RenderDoc capture of the game is 17 000 unnamed events (grass3 capture, 12-08). A label is a
        // command-buffer write the driver ignores when no tool listens; the loader or an attached tool lists
        // the extension, so it is enabled whenever it is offered, validation or not.
        if ( const auto system = vkb::SystemInfo::get_system_info( vkGetInstanceProcAddr );
             system && system.value().debug_utils_available )
            builder.enable_extension( VK_EXT_DEBUG_UTILS_EXTENSION_NAME );
        else
            LOG_INFO( "[Vulkan] {} absent: GPU captures carry no pass labels", VK_EXT_DEBUG_UTILS_EXTENSION_NAME );

        // HDR-OUTPUT: the surface lists its HDR format + colour-space pairs (scRGB / HDR10 — CapabilityCatalog::
        // DisplayOutputs) only when VK_EXT_swapchain_colorspace is on the instance; MoltenVK maps them to the
        // CAMetalLayer's EDR colour spaces. Optional: without it the catalog offers SDR alone, which is the truth.
        if ( const auto system = vkb::SystemInfo::get_system_info( vkGetInstanceProcAddr );
             system && system.value().is_extension_available( VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME ) )
            builder.enable_extension( VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME );
        else
            LOG_INFO( "[Vulkan] {} absent: the display outputs are SDR only",
                      VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME );

        // What the platform's runtimes need on the instance (VulkanDeviceExtensions.hpp), each list already
        // checked present by its runtime.
        for ( IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
        {
            const InstanceRequirements requirements = extension->InstanceExtensions();
            for ( const char* name : requirements.Extensions )
                builder.enable_extension( name );
            // The layer still validates every call it sees; it only stops replacing the driver's handles with
            // its own ids, which the runtime's SDK would otherwise carry to the driver past the layer.
            if ( validationRequested && requirements.PassesHandlesBesideTheLayers )
            {
                builder.add_validation_feature_disable( VK_VALIDATION_FEATURE_DISABLE_UNIQUE_HANDLES_EXT );
                LOG_INFO( "[Vulkan] validation layer without unique handles: {} hands the engine's handles to "
                          "the driver past the layers",
                          extension->Name() );
            }
        }

        auto built = builder.build();

        // "AVAILABLE" ONLY MEANS THE MANIFEST WAS FOUND. The loader lists a layer from its json and dlopens
        // the library named inside it only at vkCreateInstance. A packaged Debug game on a developer Mac
        // finds Homebrew's VkLayer_khronos_validation.json (a system path), but its bare library name
        // resolves through DYLD_FALLBACK_LIBRARY_PATH, which the package points at its own Frameworks —
        // so the layer "is available" and then fails with VK_ERROR_LAYER_NOT_PRESENT, and the whole
        // game aborted (PKG2). A package does not ship the layer and must not need it: that answer is
        // the same "not present" as above, said as loudly, and the instance is built without it.
        if ( !built && validationRequested && built.vk_result() == VK_ERROR_LAYER_NOT_PRESENT )
        {
            LOG_ERROR( "Validation layer VK_LAYER_KHRONOS_validation is listed but its library could not be "
                       "loaded (VK_ERROR_LAYER_NOT_PRESENT; VK_LOADER_DEBUG=layer names the path), validation "
                       "is disabled" );
            builder.request_validation_layers( false );
            built = builder.build();
        }
        if ( !built )
            return Common::MakeFormattedError<VkResult>(
                 "vk-bootstrap could not create the Vulkan instance: {} ({})", built.error().message(),
                 static_cast<int>( built.vk_result() ) );
        s_BootstrapInstance = built.value();
        s_VulkanInstance    = s_BootstrapInstance.instance;
        LOG_INFO( "[Vulkan] instance created through vk-bootstrap (engine targets Vulkan {}, minimum device {})",
                  FormatApiVersion( kMaximumApiVersion ), FormatApiVersion( kMinimumDeviceApiVersion ) );

        if ( s_DebugValidation )
        {
            auto vkCreateDebugReportCallbackEXT = (PFN_vkCreateDebugReportCallbackEXT)vkGetInstanceProcAddr(
                 s_VulkanInstance, "vkCreateDebugReportCallbackEXT" );
            DESERT_VERIFY( vkCreateDebugReportCallbackEXT != NULL, "" );
            VkDebugReportCallbackCreateInfoEXT debug_report_ci = {};
            debug_report_ci.sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT;
            debug_report_ci.flags = VK_DEBUG_REPORT_ERROR_BIT_EXT | VK_DEBUG_REPORT_WARNING_BIT_EXT |
                                    VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT;
            debug_report_ci.pfnCallback = VulkanDebugReportCallback;
            debug_report_ci.pUserData   = NULL;
            VK_CHECK_RESULT( vkCreateDebugReportCallbackEXT( s_VulkanInstance, &debug_report_ci, nullptr,
                                                             &m_DebugReportCallback ) );
        }
        VulkanLoadDebugUtilsExtensions( s_VulkanInstance );
        return Common::MakeSuccess( VK_SUCCESS );
    }

    Common::BoolResultStr VulkanContext::BeginFrame() const
    {
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeError( "the device is lost; no image is acquired for this frame." );

        const auto window = m_Window.lock();
        if ( !window )
        {
            DESERT_VERIFY( false );
        }

        // THE FRAME BOUNDARY, AND NO LONGER THE ACQUIRE. A requested swapchain rebuild is applied here, before
        // anything of the frame is recorded; the image itself is acquired late, when the frame's last pass
        // imports the back buffer (VulkanRendererAPI::ImportBackBuffer, PRESENT-COST), so the CPU builds the frame
        // before it can wait on the display.
        // ONLY WITH NOTHING ON THE RENDER TASK (OVERLAP-ON-3): the rebuild waits the device idle and releases the
        // images, the composite framebuffer and the capture staging that a frame handed to the render task may
        // still present or read. Application::Run joins before this boundary when SwapChain::RebuildPending. A
        // request raised after that check by the frame still in flight (an OUT_OF_DATE acquire or present) stays
        // pending for the next boundary, whose check joins first; the frame between is not presented, the answer
        // an OUT_OF_DATE acquire always had.
        // NOR WHILE THE LOADING PRESENTER HOLDS THE SWAPCHAIN (LOADING-GAP-3): ApplyFrameBoundaryRebuild returns
        // at once then, the presenter thread applies the request between its presents, and a request still pending
        // at its Release is applied by the first boundary after it (here).
        if ( !::Desert::Engine::RenderTask::Get().InFlight() )
            SP_CAST( VulkanSwapChain, window->GetWindowSwapChain() )->GetOutput()->ApplyFrameBoundaryRebuild();

        // Asked AFTER the rebuild too. A device that died during the PREVIOUS frame's submit is discovered
        // here — the submit itself returned VK_SUCCESS and the failure arrived asynchronously — and saying
        // so in this frame's result is what lets the loop stop now instead of one frame of illegal calls
        // later. (The frame's fence wait, the first statement of VulkanRendererAPI::BeginFrame, surfaces it as well.)
        if ( Graphic::DeviceLost::IsLost() )
            return Common::MakeError( "the device was lost while preparing this frame." );

        return BOOLSUCCESS;
    }

    void VulkanContext::RetireAfterFramesInFlight( std::function<void()> retire )
    {
        if ( !retire )
            return;
        if ( !m_VulkanAllocator )
        {
            retire(); // no frame can be recording without an allocator
            return;
        }
        m_VulkanAllocator->RT_RetireServiceObject( std::move( retire ) );
    }

    std::size_t VulkanContext::ReleaseRetiredAtViewClose()
    {
        if ( !m_VulkanAllocator )
            return 0; // nothing was queued: without an allocator a retirement runs at once (above)
        return m_VulkanAllocator->ReleaseServiceRetirementsNow();
    }

    void VulkanContext::Shutdown()
    {
        // WHAT INIT CREATED, IN REVERSE, AND IT IS REACHED NOW. `RendererContext::Shutdown` is pure
        // virtual and, until this commit, was called from NOWHERE: this body existed, destroyed the VMA
        // allocator, and never ran. VulkanLogicalDevice::Destroy calls it — the last moment at which the
        // VkDevice is still alive — because every object released below is a child of that device.
        // NO QUEUED RELEASE RUNS AFTER vmaDestroyAllocator (REVIEW-FPS13 R2): the frame loop is destroyed in
        // Renderer::Shutdown, before this, and its destructor runs its whole queue; drained here as well, so a
        // loop that ever outlived this point still has nothing queued when the allocator below goes.
        VulkanFrameLoop::DrainSubmitThread();
        CommandBufferAllocator::GetInstance().Destroy();
        // Every upload reading the stream-in ring has been waited by the line above: its buffer goes before VMA.
        VulkanUploadRing::Get().Destroy();

        if ( m_VulkanAllocator )
        {
            // The deferred-deletion queue is drained BEFORE the allocator is destroyed, for the obvious
            // reason: vmaDestroyAllocator takes the allocations with it without ever touching the VkBuffer
            // and VkImage handles built on them.
            // The frame context outlives every view (it is a process static), so its copies are handed to
            // the queue here, where the drain below still collects them; left to static destruction they
            // would be released into an allocator that no longer exists.
            ViewResourceRegistry::FrameContext().Clear();

            const std::size_t drained = m_VulkanAllocator->DrainDeletionQueue();
            if ( drained > 0 )
            {
                LOG_INFO( "[Allocator] drained {} deferred GPU object destruction(s) at teardown; these had "
                          "no frame left to be collected on.",
                          drained );
            }
            m_VulkanAllocator->Shutdown();
        }
    }

    void VulkanContext::Init()
    {
        const auto logicalDeivce = SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() );

        m_VulkanAllocator = std::make_unique<VulkanAllocator>();
        m_VulkanAllocator->Init( logicalDeivce, s_VulkanInstance );

        CommandBufferAllocator::CreateInstance( logicalDeivce );
        // No window is a valid context: the headless host (Desert/Tests/Engine/EngineHost) boots the device,
        // the allocators and the renderer without a surface. Nothing above reads the window; the swapchain
        // is the window's own (Window::SetupSwapChain) and is simply never made there.
    }

    auto VulkanContext::GetVulkanInstance() -> const VkInstance&
    {
        return s_VulkanInstance;
    }

    VkInstance VulkanContext::s_VulkanInstance;
}
