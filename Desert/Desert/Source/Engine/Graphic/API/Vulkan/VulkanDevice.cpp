#include <Common/Utilities/FileSystem.hpp>
#include <Common/Core/JobSystem.hpp> // the in-run pipeline cache write runs on a worker
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp> // WaitIdle drains the submit thread
#include <Engine/Graphic/API/Vulkan/VulkanRdgQueues.hpp>
#include <Common/Settings/MachineSettings.hpp>
#include <Engine/Graphic/PipelineCacheFile.hpp>
#include <Projects/ProjectContext.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDevice.hpp>
#include <vk-bootstrap/VkBootstrap.h>

#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanContext.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanImage.hpp> // GetImageVulkanFormat — engine format -> VkFormat
#include <Engine/Graphic/RenderConfig.hpp>
#include <Engine/Graphic/DeviceLost.hpp>

#include <Engine/Core/EngineContext.hpp>

#include <Common/Core/CrashHandler.hpp>

#include <Engine/Core/ShaderCompiler/ShaderSpirvCache.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanCapabilityCatalog.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDeviceExtensions.hpp>

#include <algorithm> // std::max — largest device-local heap
#include <array>
#include <chrono>
#include <format>
#include <vector>

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        // The blob is only valid for the GPU and driver that wrote it (the driver discards anything else),
        // so they name the file: two GPUs in one machine, or a driver update, get files of their own. Which
        // driver answered (core 1.2 driverID) decides what its blob holds: MoltenVK hands back shader source.
        struct PipelineDriver
        {
            PipelineCacheFile::DeviceIdentity Identity;
            PipelineCacheFile::DriverBlob     Blob = PipelineCacheFile::DriverBlob::Binary;
        };

        PipelineDriver PipelineIdentity( VkPhysicalDevice gpu )
        {
            VkPhysicalDeviceDriverProperties driver{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
            VkPhysicalDeviceProperties2      props2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver };
            vkGetPhysicalDeviceProperties2( gpu, &props2 );
            const VkPhysicalDeviceProperties& props = props2.properties;
            PipelineDriver result{ { props.vendorID, props.deviceID, props.driverVersion, {} },
                                   driver.driverID == VK_DRIVER_ID_MOLTENVK
                                        ? PipelineCacheFile::DriverBlob::ShaderSource
                                        : PipelineCacheFile::DriverBlob::Binary };
            static_assert( VK_UUID_SIZE == std::tuple_size_v<decltype( result.Identity.CacheUuid )> );
            std::copy( std::begin( props.pipelineCacheUUID ), std::end( props.pipelineCacheUUID ),
                       result.Identity.CacheUuid.begin() );
            return result;
        }

        // A kill -9, a crash or a lost device never reaches Destroy, and the pipelines built in that run
        // were then rebuilt from scratch on the next start. So the cache is written while the app runs,
        // as soon as the driver has built new pipelines, and at most this often while it keeps building.

        // " profile=<name>" for the caps and catalog lines under --device-profile; "" without one, so those lines
        // are unchanged when no profile is asked for.
        std::string ProfileTag( const DeviceCaps& caps )
        {
            if ( caps.Profile.Name.empty() )
                return {};
            return std::format( " profile={}", caps.Profile.Name );
        }

        // The catalog probe as the profiled device answers it (DeviceCaps::Profile). No tensor cores: the vendor
        // runtime's DLSS / DLSS-RR answer is withheld (not "refused": the card never had them), so the one
        // builder lists no DLSS and Scalability walks a saved DLSS down by its own rule. The device-local size is
        // the profile's memory. Without a profile it is ProbeCatalog's answer unchanged.
        CatalogProbe ProbeProfiledCatalog( VkPhysicalDevice physical, VkSurfaceKHR surface, const DeviceCaps& caps )
        {
            CatalogProbe probe = ProbeCatalog( physical, surface, caps );
            if ( caps.Profile.HideVendorUpscalers )
            {
                probe.DlssAvailable                  = false;
                probe.DlssRayReconstructionAvailable = false;
                probe.DlssRefused                    = false;
                probe.DlssRayReconstructionRefused   = false;
            }
            probe.DeviceLocalBytes = ProfiledDeviceLocalBytes( caps.Profile, probe.DeviceLocalBytes );
            // The builder's RayTracingAccel override (VulkanCapabilityCatalog): the profile's answer first, then
            // the measured probe. Only under a profile; without one the field keeps its "not set" default.
            if ( !caps.Profile.Name.empty() )
            {
                probe.ProfileRayTracingAccel = caps.Profile.RayTracingAccel;
                probe.ProfileArchitecture    = caps.Profile.Architecture;
            }
            return probe;
        }
    } // namespace

    VulkanPhysicalDevice::VulkanPhysicalDevice( ProbedDevice probed )
         : m_Bootstrap( std::move( probed.Physical ) ), m_DeviceCaps( std::move( probed.Caps ) )
    {
        m_PhysicalDevice                                   = m_Bootstrap->physical_device;
        const VkPhysicalDeviceProperties& deviceProperties = m_Bootstrap->properties;

        m_Capabilities.MaxStorageBufferSize         = deviceProperties.limits.maxStorageBufferRange;
        m_Capabilities.StorageBufferAlignment       = deviceProperties.limits.minStorageBufferOffsetAlignment;
        m_Capabilities.SupportsWideLines            = m_DeviceCaps.Has( Capability::WideLines );
        m_Capabilities.MaxLineWidth                 = deviceProperties.limits.lineWidthRange[1];
        m_Capabilities.StandardSampleLocations      = deviceProperties.limits.standardSampleLocations == VK_TRUE;
        m_Capabilities.SupportsAnisotropy           = m_DeviceCaps.Has( Capability::SamplerAnisotropy );
        m_Capabilities.SupportsNonSolidFill         = m_DeviceCaps.Has( Capability::FillModeNonSolid );
        m_Capabilities.SupportsTextureCompressionBC = m_DeviceCaps.Has( Capability::TextureCompressionBC );
        m_Capabilities.SupportsMultiDrawIndirect    = m_DeviceCaps.Has( Capability::MultiDrawIndirect );
        m_Capabilities.SupportsBufferDeviceAddress  = m_DeviceCaps.Has( Capability::BufferDeviceAddress );
        m_Capabilities.SupportsVisibilityBuffer64   = m_DeviceCaps.Has( Capability::ShaderInt64 ) &&
                                                      m_DeviceCaps.Has( Capability::ShaderBufferInt64Atomics ) &&
                                                      m_DeviceCaps.Has( Capability::FragmentStoresAndAtomics );
        m_Capabilities.MaxDrawIndirectCount         = deviceProperties.limits.maxDrawIndirectCount;
        m_Capabilities.SupportsDrawIndirectCount    = m_DeviceCaps.Has( Capability::DrawIndirectCount );
        m_Capabilities.SupportsShaderDrawParameters = m_DeviceCaps.Has( Capability::ShaderDrawParameters );
        // The NN layer's features, limits and kernel path, probed and selected once (DeviceCapsProbe).
        m_Capabilities.Neural = m_DeviceCaps.Neural;
        // machine.json HideRayTracing, applied at the probe (DeviceCaps::RayTracingHidden): the reason rt is off.
        m_Capabilities.RayTracingHidden = m_DeviceCaps.RayTracingHidden;

        // --- Identity ---
        m_Capabilities.Name = deviceProperties.deviceName;
        m_Capabilities.VendorId      = deviceProperties.vendorID;
        m_Capabilities.DeviceId      = deviceProperties.deviceID;
        m_Capabilities.DriverVersion = deviceProperties.driverVersion;
        switch ( deviceProperties.deviceType )
        {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                m_Capabilities.Type = Engine::DeviceType::Discrete;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                m_Capabilities.Type = Engine::DeviceType::Integrated;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
                m_Capabilities.Type = Engine::DeviceType::Virtual;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_CPU:
                m_Capabilities.Type = Engine::DeviceType::CPU;
                break;
            default:
                m_Capabilities.Type = Engine::DeviceType::Unknown;
                break;
            }
            // PCI-SIG vendor IDs. Apple reports its own rather than a PCI one on Apple Silicon.
            switch ( deviceProperties.vendorID )
            {
                case 0x10DE: m_Capabilities.VendorName = "NVIDIA"; break;
                case 0x1002:
                case 0x1022: m_Capabilities.VendorName = "AMD"; break;
                case 0x8086: m_Capabilities.VendorName = "Intel"; break;
                case 0x106B: m_Capabilities.VendorName = "Apple"; break;
                case 0x13B5: m_Capabilities.VendorName = "ARM"; break;
                case 0x5143: m_Capabilities.VendorName = "Qualcomm"; break;
                default:     m_Capabilities.VendorName = "Unknown"; break;
            }

            // --- Limits the renderer actually branches on ---
            m_Capabilities.MaxTexture2DSize       = deviceProperties.limits.maxImageDimension2D;
            m_Capabilities.MaxTextureArrayLayers  = deviceProperties.limits.maxImageArrayLayers;
            m_Capabilities.MaxColorAttachments       = deviceProperties.limits.maxColorAttachments;
            m_Capabilities.MaxComputeSharedMemorySize = deviceProperties.limits.maxComputeSharedMemorySize;
            m_Capabilities.SupportsTimestampQueries  = deviceProperties.limits.timestampComputeAndGraphics == VK_TRUE;
            m_Capabilities.TimestampPeriodNs         = deviceProperties.limits.timestampPeriod;

            // The per-stage descriptor ceilings a shader's bindings are held against (MoltenVK reports
            // Metal's, far below a desktop driver's): logged so a stage near the limit is seen at start-up.
            LOG_INFO( "[Vulkan] per-stage limits: samplers {}, sampled images {}, uniform buffers {}, storage "
                      "buffers {}, storage images {}, resources {}",
                      deviceProperties.limits.maxPerStageDescriptorSamplers,
                      deviceProperties.limits.maxPerStageDescriptorSampledImages,
                      deviceProperties.limits.maxPerStageDescriptorUniformBuffers,
                      deviceProperties.limits.maxPerStageDescriptorStorageBuffers,
                      deviceProperties.limits.maxPerStageDescriptorStorageImages,
                      deviceProperties.limits.maxPerStageResources );

            // Float render targets: RGBA32F must be usable as a colour attachment AND blendable, which is
            // what every accumulating screen-space pass (SSR trace/resolve, GI resolve, bloom) relies on.
            {
                VkFormatProperties fmt{};
                vkGetPhysicalDeviceFormatProperties( m_PhysicalDevice, VK_FORMAT_R32G32B32A32_SFLOAT, &fmt );
                constexpr VkFormatFeatureFlags kNeeded = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                                         VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                                                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                m_Capabilities.SupportsFloatRenderTargets =
                     ( fmt.optimalTilingFeatures & kNeeded ) == kNeeded;
            }

            // Device-local heap size — the budget the screen-space passes are weighed against.
            {
                const VkPhysicalDeviceMemoryProperties& memProps = m_Bootstrap->memory_properties;
                for ( uint32_t i = 0; i < memProps.memoryHeapCount; ++i )
                    if ( memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT )
                        m_Capabilities.VideoMemory = std::max<uint64_t>(
                             m_Capabilities.VideoMemory,
                             ProfiledDeviceLocalBytes( m_DeviceCaps.Profile, memProps.memoryHeaps[i].size ) );
            }

            const char* typeName = m_Capabilities.Type == Engine::DeviceType::Discrete     ? "discrete"
                                   : m_Capabilities.Type == Engine::DeviceType::Integrated ? "integrated"
                                                                                           : "other";
            LOG_INFO( "[Vulkan] GPU: {} ({}, {}, {} MB VRAM)", m_Capabilities.Name, m_Capabilities.VendorName,
                      typeName, m_Capabilities.VideoMemory / ( 1024ull * 1024ull ) );
            // WHICH driver answered (core 1.2): on macOS the ICD is the pinned MoltenVK built by
            // scripts/MacOS/BuildMoltenVK.sh, and this line is how a run proves it was not Homebrew's.
            // The device's cross-API identity (core 1.1) rides the same query: GpuCapabilities::DeviceUuid.
            VkPhysicalDeviceIDProperties     ids{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
            VkPhysicalDeviceDriverProperties driver{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ids };
            VkPhysicalDeviceProperties2      props2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver };
            vkGetPhysicalDeviceProperties2( m_PhysicalDevice, &props2 );
            std::copy_n( ids.deviceUUID, VK_UUID_SIZE, m_Capabilities.DeviceUuid.begin() );
            std::copy_n( ids.deviceLUID, VK_LUID_SIZE, m_Capabilities.DeviceLuid.begin() );
            m_Capabilities.DeviceLuidValid = ids.deviceLUIDValid == VK_TRUE;
            LOG_INFO( "[Vulkan] Driver: {} ({}), conformance {}.{}.{}.{}", driver.driverName, driver.driverInfo,
                      driver.conformanceVersion.major, driver.conformanceVersion.minor,
                      driver.conformanceVersion.subminor, driver.conformanceVersion.patch );
            LOG_INFO( "[Vulkan] Caps: maxTex2D {}, colorAttachments {}, float RTs {}, "
                      "timestamps {} (period {} ns/tick)",
                      m_Capabilities.MaxTexture2DSize, m_Capabilities.MaxColorAttachments,
                      m_Capabilities.SupportsFloatRenderTargets ? "yes" : "NO",
                      m_Capabilities.SupportsTimestampQueries ? "yes" : "no", m_Capabilities.TimestampPeriodNs );
            LOG_INFO( "[Vulkan] Caps: textureCompressionBC (BC1-BC7) {}",
                      m_Capabilities.SupportsTextureCompressionBC ? "supported -> enabled on the device"
                                                                  : "NOT supported -- no BC textures" );

            Graphic::RenderConfig::SetWideLines( m_Capabilities.SupportsWideLines ); // clamp debug-line width if false

            // The selectable lists, built once from probed facts (VulkanCapabilityCatalog.hpp). The surface half
            // (display outputs, present modes beyond FIFO) is probed when the first swapchain's surface exists.
            m_RuntimeOffers = AskRuntimeOffers();
            m_Capabilities.Catalog =
                 BuildCapabilityCatalog( ProbeProfiledCatalog( m_PhysicalDevice, VK_NULL_HANDLE, m_DeviceCaps ) );
            LOG_INFO( "[Vulkan] {}{}", Common::Scalability::FormatCatalog( m_Capabilities.Catalog ),
                      ProfileTag( m_DeviceCaps ) );

            m_QueueFamilyProperties = m_Bootstrap->get_queue_families();
            m_DepthFormat           = FindDepthFormat();
    }

    void VulkanPhysicalDevice::ProbeSurface( VkSurfaceKHR surface )
    {
        if ( m_SurfaceProbed || surface == VK_NULL_HANDLE )
            return;
        m_SurfaceProbed        = true;
        m_ProbedSurface        = surface;
        m_RuntimeOffers        = AskRuntimeOffers();
        m_Capabilities.Catalog =
             BuildCapabilityCatalog( ProbeProfiledCatalog( m_PhysicalDevice, surface, m_DeviceCaps ) );
        LOG_INFO( "[Vulkan] with the surface: {}{}", Common::Scalability::FormatCatalog( m_Capabilities.Catalog ),
                  ProfileTag( m_DeviceCaps ) );
        PublishCatalog();
    }

    VulkanPhysicalDevice::RuntimeOffers VulkanPhysicalDevice::AskRuntimeOffers()
    {
        CatalogProbe runtimes;
        for ( const IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
            extension->AmendCatalogProbe( runtimes );
        return { .Dlss                         = runtimes.DlssAvailable,
                 .DlssRayReconstruction        = runtimes.DlssRayReconstructionAvailable,
                 .DlssRefused                  = runtimes.DlssRefused,
                 .DlssRayReconstructionRefused = runtimes.DlssRayReconstructionRefused,
                 .Xess                         = runtimes.XessAvailable,
                 .MetalFx                      = runtimes.MetalFxAvailable };
    }

    void VulkanPhysicalDevice::RefreshRuntimeOffers()
    {
        // The driver's half of the probe cannot change while the device lives; the runtimes' half can.
        const RuntimeOffers now = AskRuntimeOffers();
        if ( now == m_RuntimeOffers )
            return;
        // Rebuilt whole from the probe, as at the surface, so the one builder's rules (DLSS NVIDIA-only, RR
        // beside DLSS) hold; the surface is the one the catalog was completed with (none on a windowless host).
        m_RuntimeOffers        = now;
        m_Capabilities.Catalog =
             BuildCapabilityCatalog( ProbeProfiledCatalog( m_PhysicalDevice, m_ProbedSurface, m_DeviceCaps ) );
        LOG_WARN( "[Vulkan] a vendor runtime changed what it offers: {}{}",
                  Common::Scalability::FormatCatalog( m_Capabilities.Catalog ), ProfileTag( m_DeviceCaps ) );
        PublishCatalog();
    }

    void VulkanPhysicalDevice::PublishCatalog()
    {
        // Both readers of the catalog get the rebuilt one: the quality resolution, and EngineContext's copy that
        // the swapchain resolves its present mode from (ARCH-AUDIT A: that copy was taken at device creation,
        // when the catalog listed FIFO alone, so VSync Off presented FIFO and capped the frame at the display).
        Common::Scalability::QualityState::ReplaceCatalog( m_Capabilities.Catalog );
        EngineContext::GetInstance().RefreshCapabilities( m_Capabilities );
    }

    Common::ResultStr<std::shared_ptr<VulkanPhysicalDevice>> VulkanPhysicalDevice::Create( ProbedDevice probed )
    {
        auto device = std::make_shared<VulkanPhysicalDevice>( std::move( probed ) );

        int requestedQueueTypes = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        device->m_QueueFamilyIndices = device->GetQueueFamilyIndices( requestedQueueTypes );

        // REFUSE HERE, ONCE, BY NAME — this is what makes every reader downstream able to take a plain
        // index. The three lines below used to read `.value_or( -1 )`, which handed Vulkan a queue family
        // index of 0xFFFFFFFF and let device creation carry on; the five readers further out unwrapped the
        // same optionals with `.value()` and `*`, so a driver reporting no graphics family produced either
        // an uncaught std::bad_optional_access inside a constructor or undefined behaviour, depending on
        // which of them ran first. GetQueueFamilyIndices() already falls the compute and transfer families
        // back to the graphics one, so all three are present exactly when the graphics family is.
        // A plain reference, not `device->...`: the static analyser forgets a has_value() check across the
        // smart pointer's operator->, so the unwraps below would read as unchecked.
        const auto& families = device->m_QueueFamilyIndices;
        if ( !families.GraphicsFamily || !families.ComputeFamily || !families.TransferFamily )
        {
            const auto spell = []( const auto& family ) { return family ? std::to_string( *family ) : "none"; };
            return Common::MakeFormattedError<std::shared_ptr<VulkanPhysicalDevice>>(
                 "the selected physical device reports no usable queue families for the work this engine "
                 "submits — graphics: {}, compute: {}, transfer: {} (of {} families the driver listed)",
                 spell( families.GraphicsFamily ), spell( families.ComputeFamily ),
                 spell( families.TransferFamily ), device->m_QueueFamilyProperties.size() );
        }

        device->m_ResolvedQueueFamilies.Graphics = *families.GraphicsFamily;
        device->m_ResolvedQueueFamilies.Compute  = *families.ComputeFamily;
        device->m_ResolvedQueueFamilies.Transfer = *families.TransferFamily;
        device->m_ResourceSharing = VulkanResourceSharing::FromFamilies(
             device->m_ResolvedQueueFamilies.Graphics, device->m_ResolvedQueueFamilies.Compute,
             device->m_ResolvedQueueFamilies.Transfer );
        device->m_QueueFamiliesResolved          = true;

        return Common::MakeSuccess( std::move( device ) );
    }

    std::shared_ptr<VulkanLogicalDevice> VulkanLogicalDevice::Current()
    {
        return SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() );
    }

    Common::ResultStr<std::shared_ptr<VulkanLogicalDevice>>
    VulkanLogicalDevice::Create( const RhiSelection& selection )
    {
        // machine.json is the one place a machine withholds a capability from the engine (NO-RT): read here, once,
        // before the probe, so the device is created as the restricted card would create it.
        // --device-profile and --adapter arrive in the RhiSelection the host resolved before the backend existed.
        const auto&              machine = Common::Settings::MachineSettings::Get();
        const DeviceRestrictions restrictions{ .HideRayTracing        = machine.HideRayTracing,
                                               .HideOpacityMicromap   = machine.HideOpacityMicromap,
                                               .HideInvocationReorder = machine.HideInvocationReorder,
                                               .Profile               = selection.Profile,
                                               .Adapter               = selection.Adapter };
        auto                     probed = SelectDevice( VulkanContext::GetBootstrapInstance(), restrictions );
        if ( !probed )
            return Common::MakeError<std::shared_ptr<VulkanLogicalDevice>>( probed.GetError() );
        if ( restrictions.HideRayTracing )
            LOG_WARN( "[Vulkan] ray tracing hidden by {} (HideRayTracing): acceleration_structure, ray_query and "
                      "ray_tracing_pipeline are not enabled; the renderer runs the non-RT methods",
                      Common::Settings::MachineSettings::File().string() );
        // THE START-UP TABLE, ONE LINE: which device, which driver, which version, and every row of
        // DeviceCaps as core / ext / no ("!" marks the required set).
        if ( !restrictions.Profile.Name.empty() )
            LOG_WARN( "[Vulkan] device profile {} (--device-profile): the probe withholds what that card lacks, "
                      "device-local heaps capped at {} MiB; its speed is not imitated",
                      restrictions.Profile.Name, restrictions.Profile.VideoMemoryMiB );
        LOG_INFO( "[Vulkan] {}{}", FormatCapsTable( probed.GetValue().Caps ),
                  ProfileTag( probed.GetValue().Caps ) );
        LOG_INFO( "[Vulkan] {}", FormatDescriptorLimits( probed.GetValue().Caps ) );
        // The NN layer's line (NeuralComputeCaps.hpp): the kernel path chosen and every field it was chosen from.
        LOG_INFO( "[Vulkan] {}", Engine::FormatNeuralComputeCaps( probed.GetValue().Caps.Neural ) );

        // A platform runtime enables what it needs on the chosen device before the catalog is probed from it and
        // before vkCreateDevice (VulkanDeviceExtensions.hpp).
        for ( IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
            extension->OnPhysicalDeviceSelected( VulkanContext::GetVulkanInstance(), *probed.GetValue().Physical );

        auto physical = VulkanPhysicalDevice::Create( probed.ExtractValue() );
        if ( !physical )
            return Common::MakeError<std::shared_ptr<VulkanLogicalDevice>>( physical.GetError() );

        auto device = std::make_shared<VulkanLogicalDevice>( physical.ExtractValue() );
        if ( const auto created = device->CreateDevice(); !created )
            return Common::MakeError<std::shared_ptr<VulkanLogicalDevice>>( created.GetError() );

        // CR1c: a crash report names the GPU this process renders on, from the device just created (not a
        // DXGI adapter guess). Before this line a report says gpu=unknown, which is then the truth.
        // vk-bootstrap already queried the properties when it selected the device (VKF1); no second query.
        const VkPhysicalDeviceProperties& props = device->m_PhysicalDevice->GetBootstrapDevice().properties;
        Common::Crash::SetGpu( { .name          = props.deviceName,
                                 .vendorId      = props.vendorID,
                                 .deviceId      = props.deviceID,
                                 .driverVersion = props.driverVersion,
                                 .apiVersion    = props.apiVersion } );
        return Common::MakeSuccess( std::move( device ) );
    }

    VulkanLogicalDevice::VulkanLogicalDevice( std::shared_ptr<VulkanPhysicalDevice> physicalDevice )
         : m_PhysicalDevice( std::move( physicalDevice ) ),
           m_DeviceName( m_PhysicalDevice->GetDeviceCaps().DeviceName )
    {
    }

    VulkanLogicalDevice::~VulkanLogicalDevice()
    {
        Destroy();
    }

    const Engine::GpuCapabilities& VulkanLogicalDevice::GetCapabilities() const
    {
        return m_PhysicalDevice->GetCapabilities();
    }

    void VulkanLogicalDevice::WaitIdle() const
    {
        // THE FRAMES HANDED TO THE SUBMIT THREAD ARE DEVICE WORK TOO (VK-SUBMIT-THREAD): drained first, and
        // before the queue lock, which that thread needs to submit them. Also on a lost device: a present still
        // running there must be out before the swapchain release that follows this call.
        VulkanFrameLoop::DrainSubmitThread();
        // Nothing can be outstanding on a lost device, so this can only report the loss again. Skipping it
        // is what keeps the teardown path free of calls that add nothing but log noise.
        if ( !Graphic::DeviceLost::AllowWork() )
            return;

        const std::scoped_lock queues( m_QueueMutex );
        const VkResult         idle = m_Presentation.vkDeviceWaitIdle( m_LogicalDevice );
        if ( idle != VK_SUCCESS && !NoteIfDeviceLost( idle, "vkDeviceWaitIdle", __FILE__, __LINE__ ) )
            LOG_ERROR( "[Device] vkDeviceWaitIdle failed: {}", VkResultToString( idle ) );
    }

    Engine::DeviceMemoryReport VulkanLogicalDevice::QueryMemory() const
    {
        Engine::DeviceMemoryReport report;

        // THE QUERY IS MADE HERE, EVERY CALL, INTO A LOCAL. There is no member holding the last answer,
        // deliberately: the spec's words for these numbers are "a rough estimate" that is "not
        // invariant", so a stored copy would be a reading of an instant that has passed, presented with
        // the authority of a fact. Whatever this costs, it costs less than a wrong budget.
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;

        VkPhysicalDeviceMemoryProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        // Chained ONLY when the extension was enabled on this device. Chaining it otherwise is undefined
        // behaviour whose observed shape is a struct nobody wrote to, i.e. zeros — and zero usage on a
        // loaded device is the one wrong answer this whole readout exists to stop us believing.
        properties.pNext = m_MemoryBudgetEnabled ? static_cast<void*>( &budget ) : nullptr;

        vkGetPhysicalDeviceMemoryProperties2( m_PhysicalDevice->GetVulkanPhysicalDevice(), &properties );

        report.BudgetKnown = m_MemoryBudgetEnabled;
        const uint32_t heaps =
             std::min( properties.memoryProperties.memoryHeapCount, uint32_t{ VK_MAX_MEMORY_HEAPS } );
        report.Heaps.reserve( heaps );
        for ( uint32_t heap = 0; heap < heaps; ++heap )
        {
            Engine::DeviceMemoryHeap row;
            row.Size = properties.memoryProperties.memoryHeaps[heap].size;
            row.DeviceLocal =
                 ( properties.memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) != 0;
            if ( m_MemoryBudgetEnabled )
            {
                row.Budget = budget.heapBudget[heap];
                row.Usage  = budget.heapUsage[heap];
            }
            // --device-profile: a device-local heap is the profiled card's (VMA allocates within the same cap,
            // VulkanAllocator::Init), so every budget reader weighs against that card's memory.
            const DeviceProfile& profile = m_PhysicalDevice->GetDeviceCaps().Profile;
            if ( row.DeviceLocal && profile.VideoMemoryMiB != 0 )
            {
                row.Size   = ProfiledDeviceLocalBytes( profile, row.Size );
                row.Budget = std::min<uint64_t>( row.Budget, row.Size );
            }
            report.Heaps.push_back( row );
        }

        return report;
    }

    std::string VulkanLogicalDevice::GetName() const
    {
        return m_DeviceName;
    }

    VkResult VulkanLogicalDevice::SubmitToQueue( VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits,
                                                 VkFence fence ) const
    {
        const std::scoped_lock queues( m_QueueMutex );
        return vkQueueSubmit( queue, submitCount, submits, fence );
    }

    VkResult VulkanLogicalDevice::PresentToQueue( VkQueue queue, const VkPresentInfoKHR& present ) const
    {
        const std::scoped_lock queues( m_QueueMutex );
        return m_Presentation.vkQueuePresentKHR( queue, &present );
    }

    std::unique_lock<std::mutex> VulkanLogicalDevice::LockQueues() const
    {
        return std::unique_lock<std::mutex>( m_QueueMutex );
    }

    VkResult VulkanLogicalDevice::WaitQueueIdle( VkQueue                             queue,
                                                 const std::unique_lock<std::mutex>& held ) const noexcept
    {
        // The caller's own queue lock (LockQueues), kept across this wait and the destruction after it.
        if ( !held.owns_lock() || held.mutex() != &m_QueueMutex )
            return VK_ERROR_INITIALIZATION_FAILED;
        if ( !Graphic::DeviceLost::AllowWork() )
            return VK_ERROR_DEVICE_LOST;
        const VkResult idle = vkQueueWaitIdle( queue );
        if ( idle != VK_SUCCESS && !NoteIfDeviceLost( idle, "vkQueueWaitIdle", __FILE__, __LINE__ ) )
            LOG_ERROR( "[Device] vkQueueWaitIdle failed: {}", VkResultToString( idle ) );
        return idle;
    }

    void VulkanLogicalDevice::Destroy()
    {
        if ( m_LogicalDevice != VK_NULL_HANDLE )
        {
            // Same reason as WaitIdle above; vkDestroyPipelineCache and vkDestroyDevice below stay legal on
            // a lost device, which is what makes an orderly close possible at all.
            if ( Graphic::DeviceLost::AllowWork() )
            {
                const std::scoped_lock queues( m_QueueMutex );
                m_Presentation.vkDeviceWaitIdle( m_LogicalDevice );
            }

            // THE LAST MOMENT AT WHICH THIS DEVICE IS STILL ALIVE, and therefore the only place from which
            // every one of its children can be released. The order below this line was already correct and
            // the leak was never in it: `vkDestroyDevice(): VkDevice has 6599 leaked objects` on a normal
            // close, of which 6 370 were sitting in the renderer context's deferred-deletion queue (drained
            // only from VulkanRendererAPI::PresentFinalImage, and shutdown releases the engine's whole content
            // AFTER the last frame) and 220 were the command pools and their one-off buffers, which nothing had
            // ever been written to destroy.
            //
            // It is called from HERE rather than from ~VulkanContext because Application's members die
            // window -> device -> context: by the time the context is destroyed this device is already
            // gone, so a release there would free device children through a destroyed device. Every owner
            // that queues work — the swapchain included — has already run by the time we get here.
            // The table's own missing texture goes while the context can still retire its image.
            if ( m_Bindless )
                m_Bindless->ReleaseMissingTexture();
            if ( const auto context = EngineContext::GetInstance().GetRendererContext() )
                context->Shutdown();

            // Every texture, slot and graph pass that held a sampler is gone with the content released above;
            // the table's sets name those samplers, so it goes first; the samplers last before the device.
            m_Bindless.reset();
            m_Samplers.reset();

            // The GPU is idle (above): a platform runtime releases what it made on this device while it exists.
            // Its presentation proxies go first: the runtime unloads them in OnDeviceDestroying (slShutdown, then
            // the interposer's FreeLibrary), and nothing presents past this point.
            m_Presentation = {};
            for ( IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
                extension->OnDeviceDestroying();

            if ( m_PipelineCache != VK_NULL_HANDLE )
            {
                const std::lock_guard persistLock( m_PersistMutex );
                // The in-run write on a worker finishes first: it reads this cache and owns the hash.
                if ( m_PersistWrite.valid() )
                    if ( const auto inRun = m_PersistWrite.get(); !inRun )
                        LOG_WARN( "[PipelineCache] not written: {}", inRun.GetError() );
                // The pipelines built since the last in-run write (PersistPipelineCache is throttled).
                if ( const auto written = WritePipelineCache(); !written )
                    LOG_WARN( "[PipelineCache] not written at exit: {}", written.GetError() );
                vkDestroyPipelineCache( m_LogicalDevice, m_PipelineCache, nullptr );
                m_PipelineCache = VK_NULL_HANDLE;
            }
            vkDestroyDevice( m_LogicalDevice, nullptr );
            m_LogicalDevice = VK_NULL_HANDLE;
        }
    }

    Common::ResultStr<bool> VulkanLogicalDevice::CreateDevice()
    {
        // THE ENABLED SET IS THE PROBED SET. Every feature and extension this device gets was enabled on
        // m_Bootstrap by DeviceCapsProbe, on the route DeviceCaps planned and only where the driver said
        // yes — required rows, optional ones (wideLines, anisotropy, textureCompressionBC, memory budget,
        // portability_subset where MoltenVK advertises it, ray tracing) and the 1.2/1.3 ones VKF2 will
        // build on. Nothing is added here, so DeviceCaps::Has() is the truth about this VkDevice.
        //
        // textureCompressionBC in particular: the spec allows BC images only when the feature is ENABLED,
        // and on MoltenVK its absence is undetectable (measured 2026-09-23: a BC7 image creates, uploads
        // and samples bit-exact with the feature off, validation 1.4.350.1 silent) — so the enable is
        // the table row, not something a run on this machine could catch.
        m_MemoryBudgetEnabled = m_PhysicalDevice->GetDeviceCaps().Has( Capability::MemoryBudget );
        if ( !m_MemoryBudgetEnabled )
        {
            LOG_WARN( "[Device] VK_EXT_memory_budget is absent; device-memory usage will report as "
                      "unknown rather than as zero." );
        }

        // Same queues as ever: graphics, plus compute and transfer when they live in other families.
        const uint32_t                           graphics = m_PhysicalDevice->GetGraphicsFamily();
        const uint32_t                           compute  = m_PhysicalDevice->GetComputeFamily();
        const uint32_t                           transfer = m_PhysicalDevice->GetTransferFamily();
        std::vector<vkb::CustomQueueDescription> queues;
        queues.emplace_back( graphics, std::vector<float>{ 1.0f } );
        if ( compute != graphics )
            queues.emplace_back( compute, std::vector<float>{ 1.0f } );
        if ( transfer != graphics && transfer != compute )
            queues.emplace_back( transfer, std::vector<float>{ 1.0f } );

        vkb::DeviceBuilder builder( m_PhysicalDevice->GetBootstrapDevice() );
        builder.custom_queue_setup( queues );
        auto built = builder.build();
        if ( !built )
            return Common::MakeFormattedError<bool>(
                 "vk-bootstrap could not create the logical device on '{}': {} ({})", m_DeviceName,
                 built.error().message(), static_cast<int>( built.vk_result() ) );
        m_LogicalDevice = built.value().device;

        // Acceleration-structure entry points exist only through the device and only where the probe enabled
        // the extension (DeviceCaps). An enabled extension whose functions do not resolve is a broken driver,
        // not a device without ray tracing: refuse it rather than run with half a table.
        const VkDevice device = m_LogicalDevice;
        m_RayTracingFunctions =
             LoadRayTracingDeviceFunctions( m_PhysicalDevice->GetDeviceCaps(), [device]( const char* name )
                                            { return vkGetDeviceProcAddr( device, name ); } );
        SetRdgRayTracingShaderStages( m_PhysicalDevice->GetDeviceCaps().Has( Capability::RayTracingPipeline ) );
        if ( m_PhysicalDevice->GetDeviceCaps().Has( Capability::AccelerationStructure ) &&
             !m_RayTracingFunctions.Complete() )
            return Common::MakeFormattedError<bool>(
                 "'{}' enabled VK_KHR_acceleration_structure but vkGetDeviceProcAddr did not resolve all of its "
                 "entry points",
                 m_DeviceName );

        vkGetDeviceQueue( m_LogicalDevice, m_PhysicalDevice->GetGraphicsFamily(), 0, &m_GraphicsQueue );
        vkGetDeviceQueue( m_LogicalDevice, m_PhysicalDevice->GetComputeFamily(), 0, &m_ComputeQueue );
        vkGetDeviceQueue( m_LogicalDevice, m_PhysicalDevice->GetTransferFamily(), 0, &m_TransferQueue );

        VulkanDeviceHandles handles;
        handles.Instance              = VulkanContext::GetVulkanInstance();
        handles.PhysicalDevice        = m_PhysicalDevice->GetBootstrapDevice().physical_device;
        handles.Device                = m_LogicalDevice;
        handles.GraphicsFamily        = graphics;
        handles.ComputeFamily         = compute;
        handles.GraphicsQueuesCreated = 1;
        handles.ComputeQueuesCreated  = 1;
        for ( IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
            extension->OnDeviceCreated( handles );
        // Before any swapchain exists (a swapchain is made on this device): the swapchain is created, acquired,
        // presented and destroyed through the same entry points for its whole life.
        for ( const IVulkanDeviceExtension* extension : VulkanDeviceExtensions() )
            extension->AmendPresentationDispatch( m_Presentation );

        CreatePipelineCache();
        m_Samplers = std::make_unique<VulkanSamplerCache>( m_LogicalDevice );

        return Common::MakeSuccess( true );
    }

    VulkanSamplerCache& VulkanLogicalDevice::GetSamplerCache()
    {
        DESERT_VERIFY( m_Samplers != nullptr,
                       "GetSamplerCache: the device was not created or is already destroyed" );
        return *m_Samplers;
    }

    VulkanBindlessTextureTable& VulkanLogicalDevice::GetBindlessTextureTable()
    {
        if ( m_Bindless )
            return *m_Bindless;
        DESERT_VERIFY( m_LogicalDevice != VK_NULL_HANDLE,
                       "GetBindlessTextureTable: the device was not created or is already destroyed" );
        const DescriptorIndexingLimits& limits = m_PhysicalDevice->GetDeviceCaps().DescriptorIndexing;
        const uint32_t                  ceiling =
             BindlessCapacityCeiling( kBindlessInitialTextureCapacity, limits.SampledImageCeiling() );
        // Published before Initialize: the missing texture registers itself through this getter.
        m_Bindless = std::make_unique<VulkanBindlessTextureTable>( m_LogicalDevice, ceiling, &AcquireSlotSampler );
        const auto initialized = m_Bindless->Initialize();
        DESERT_VERIFY( initialized.IsSuccess(), "{}",
                       initialized.IsSuccess() ? std::string{} : initialized.GetError() );
        return *m_Bindless;
    }

    VulkanSamplerCache& EngineSamplerCache()
    {
        return SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )->GetSamplerCache();
    }

    void VulkanLogicalDevice::CreatePipelineCache()
    {
        // Seed the cache from this user's blob for this device. It lives in the USER's directory, never in
        // the install (a protected install cannot be written, and before PSO1 a package wrote its blob into
        // its own folder). PipelineCacheFile::PlanDirectory decides which file of this GPU lives: on a binary
        // driver this device+driver's one (every older driver's file is deleted), on MoltenVK none at all
        // (its blob is shader source that would be Metal-compiled here, before the window). Our header
        // refuses another device's or a torn file with a reason; the driver's own header check stays behind it.
        const PipelineDriver pipelineDriver = PipelineIdentity( m_PhysicalDevice->GetVulkanPhysicalDevice() );
        m_PipelineIdentity                  = pipelineDriver.Identity;
        std::string                                  initial;
        const std::optional<PipelineCacheFile::Host> host = PipelineCacheFile::DeclaredHost();
        if ( !Project::ProjectContext::HasProject() )
        {
            LOG_ERROR( "[PipelineCache] no project is open, so there is no per-user cache path; pipelines "
                       "build uncached and nothing is persisted this run" );
        }
        else if ( !host )
        {
            LOG_ERROR( "[PipelineCache] the host never declared itself editor or game "
                       "(PipelineCacheFile::DeclareHost), so there is no per-user cache path; pipelines build "
                       "uncached and nothing is persisted this run" );
        }
        else
        {
            const std::string&          name = Project::ProjectContext::Current().Name;
            const std::filesystem::path userDir =
                 *host == PipelineCacheFile::Host::Game
                      ? Common::Settings::GameUserDirectory( name )
                      : std::filesystem::path( Project::ProjectContext::ConfigDirectory() );
            const std::filesystem::path dir = PipelineCacheFile::Directory( *host, userDir, name );
            std::error_code             ec;
            std::filesystem::create_directories( dir, ec );
            if ( ec )
            {
                LOG_ERROR( "[PipelineCache] cannot create '{}': {}; nothing is persisted this run", dir.string(),
                           ec.message() );
            }
            else
            {
                std::vector<std::filesystem::path> filesInDir;
                for ( std::filesystem::directory_iterator it( dir, ec ), end; !ec && it != end; it.increment( ec ) )
                {
                    std::error_code typeEc;
                    if ( it->is_regular_file( typeEc ) )
                        filesInDir.push_back( it->path() );
                }
                if ( ec )
                {
                    LOG_ERROR( "[PipelineCache] cannot list '{}': {}; no stale file is deleted this run",
                               dir.string(), ec.message() );
                }
                const PipelineCacheFile::DirectoryPlan plan =
                     PipelineCacheFile::PlanDirectory( pipelineDriver.Blob, m_PipelineIdentity, dir, filesInDir );
                for ( const PipelineCacheFile::StaleFile& stale : plan.Delete )
                {
                    std::error_code sizeEc;
                    const uintmax_t bytes = std::filesystem::file_size( stale.Path, sizeEc );
                    std::error_code removeEc;
                    if ( std::filesystem::remove( stale.Path, removeEc ) )
                    {
                        if ( sizeEc )
                        {
                            LOG_INFO( "[PipelineCache] '{}' deleted (size unknown: {}): {}", stale.Path.string(),
                                      sizeEc.message(), stale.Reason );
                        }
                        else
                        {
                            LOG_INFO( "[PipelineCache] '{}' deleted ({} bytes): {}", stale.Path.string(), bytes,
                                      stale.Reason );
                        }
                    }
                    else
                    {
                        LOG_ERROR( "[PipelineCache] '{}' is stale ({}) but cannot be deleted: {}",
                                   stale.Path.string(), stale.Reason,
                                   removeEc ? removeEc.message() : std::string( "it is gone" ) );
                    }
                }
                if ( plan.Keep )
                {
                    m_PipelineCacheFile = *plan.Keep;
                }
                else
                {
                    LOG_INFO( "[PipelineCache] not persisted: {}", plan.Refusal );
                }
            }
        }
        if ( !m_PipelineCacheFile.empty() )
        {
            std::error_code ec;
            if ( !std::filesystem::is_regular_file( m_PipelineCacheFile, ec ) )
            {
                LOG_INFO( "[PipelineCache] '{}': no file, created empty", m_PipelineCacheFile.string() );
            }
            else if ( auto read = Common::Utils::FileSystem::ReadFileContent( m_PipelineCacheFile ); !read )
            {
                LOG_ERROR( "[PipelineCache] '{}' unreadable ({}); created empty", m_PipelineCacheFile.string(),
                           read.GetError() );
            }
            else if ( auto decoded = PipelineCacheFile::Decode( m_PipelineIdentity, read.GetValue() );
                      !decoded.Blob )
            {
                LOG_WARN( "[PipelineCache] '{}' refused: {}; created empty", m_PipelineCacheFile.string(),
                          decoded.Refusal );
            }
            else
            {
                initial = std::move( *decoded.Blob );
                LOG_INFO( "[PipelineCache] '{}': seeded from {} bytes", m_PipelineCacheFile.string(),
                          initial.size() );
            }
        }
        m_PersistedPipelineHash = initial.empty() ? 0 : PipelineCacheFile::HashBytes( initial );

        const VkPipelineCacheCreateInfo info{ .sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                              .pNext           = nullptr,
                                              .flags           = 0,
                                              .initialDataSize = initial.size(),
                                              .pInitialData    = initial.empty() ? nullptr : initial.data() };
        if ( const VkResult r = vkCreatePipelineCache( m_LogicalDevice, &info, nullptr, &m_PipelineCache );
             r != VK_SUCCESS )
        {
            // Non-fatal: pipelines are still built, each one from scratch, and nothing is persisted this run.
            LOG_WARN( "[PipelineCache] vkCreatePipelineCache ({} seed bytes) = {}; pipelines build uncached",
                      initial.size(), static_cast<int>( r ) );
            m_PipelineCache = VK_NULL_HANDLE;
        }
    }

    Common::BoolResultStr VulkanLogicalDevice::PersistPipelineCache()
    {
        // OFF THE FRAME (WQH p3): vkGetPipelineCacheData of a warm cache plus the atomic file write were 200-290 ms
        // of the frame they fell on (the frame after Stop, among others). The frame only asks whether a write is
        // due and hands it to a worker; the cache is internally synchronised, so pipelines keep building meanwhile
        // (a partial read is the VK_INCOMPLETE case WritePipelineCache already takes). The previous write's
        // failure is reported here, one frame late.
        // No file on this driver (MoltenVK) or no per-user path: nothing to schedule, no job per frame.
        if ( m_PipelineCacheFile.empty() )
            return Common::MakeSuccess( true );
        // Asked by the frame and by every worker whose pipeline compile lands; one schedule, one write in flight.
        const std::lock_guard lock( m_PersistMutex );
        Common::BoolResultStr previous = Common::MakeSuccess( true );
        if ( m_PersistWrite.valid() )
        {
            if ( m_PersistWrite.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
                return Common::MakeSuccess( true ); // still writing: the schedule is asked again next frame
            previous = m_PersistWrite.get();
        }
        const uint64_t built =
             Core::ReadShaderPhaseTimes().Calls[static_cast<size_t>( Core::ShaderPhase::PipelineCreate )];
        if ( m_PersistSchedule.Due( built, std::chrono::steady_clock::now() ) )
            m_PersistWrite = Common::JobSystem::Get().Async( [this]() noexcept { return WritePipelineCache(); } );
        return previous;
    }

    Common::BoolResultStr VulkanLogicalDevice::WritePipelineCache()
    {
        if ( m_PipelineCache == VK_NULL_HANDLE || m_PipelineCacheFile.empty() )
            return Common::MakeSuccess( true );

        // A lost device has nothing to hand back, and asking it is one more call after the point where the
        // engine promised to stop. Losing one run's accumulated pipeline binaries costs a slower next
        // start; it costs nothing that matters.
        if ( !Graphic::DeviceLost::AllowWork() )
            return Common::MakeSuccess( true );

        size_t size = 0;
        if ( const VkResult r = vkGetPipelineCacheData( m_LogicalDevice, m_PipelineCache, &size, nullptr );
             r != VK_SUCCESS )
            return Common::MakeError<bool>(
                 std::format( "pipeline cache: vkGetPipelineCacheData (size) = {}", static_cast<int>( r ) ) );
        std::string data( size, '\0' );
        // VK_INCOMPLETE: another thread built a pipeline between the two calls, and the driver returned what
        // fit (the spec's partial read, header first). Written as is; the driver re-validates it on load, and
        // the count that moved schedules the next write.
        if ( const VkResult r = vkGetPipelineCacheData( m_LogicalDevice, m_PipelineCache, &size, data.data() );
             r != VK_SUCCESS && r != VK_INCOMPLETE )
            return Common::MakeError<bool>( std::format( "pipeline cache: vkGetPipelineCacheData ({} bytes) = {}",
                                                         size, static_cast<int>( r ) ) );
        data.resize( size );

        // The same bytes as the entry already on disk: nothing was learned, and nothing is rewritten.
        const uint64_t hash = PipelineCacheFile::HashBytes( data );
        if ( hash == m_PersistedPipelineHash )
            return Common::MakeSuccess( true );
        // Written to a temporary and renamed over the file: a kill in the middle leaves the previous blob or
        // the new one, never a torn file (and a torn one would be refused by the header anyway).
        auto stored = Common::Utils::FileSystem::WriteContentToFileAtomic(
             m_PipelineCacheFile, PipelineCacheFile::Encode( m_PipelineIdentity, data ) );
        if ( !stored )
            return Common::MakeError<bool>(
                 std::format( "pipeline cache: '{}': {}", m_PipelineCacheFile.string(), stored.GetError() ) );
        m_PersistedPipelineHash = hash;
        return stored;
    }

    VulkanPhysicalDevice::QueueFamilyIndices VulkanPhysicalDevice::GetQueueFamilyIndices( int flags )
    {
        QueueFamilyIndices indices;

        if ( flags & VK_QUEUE_COMPUTE_BIT )
        {
            for ( uint32_t i = 0; i < (uint32_t)m_QueueFamilyProperties.size(); i++ )
            {
                auto& queueFamilyProperties = m_QueueFamilyProperties[i];
                if ( ( queueFamilyProperties.queueFlags & VK_QUEUE_COMPUTE_BIT ) &&
                     ( ( queueFamilyProperties.queueFlags & VK_QUEUE_GRAPHICS_BIT ) == 0 ) )
                {
                    indices.ComputeFamily = i;
                    break;
                }
            }
        }

        if ( ( flags & VK_QUEUE_TRANSFER_BIT ) )
        {
            for ( uint32_t i = 0; i < (uint32_t)m_QueueFamilyProperties.size(); i++ )
            {
                auto& queueFamilyProperties = m_QueueFamilyProperties[i];
                if ( ( queueFamilyProperties.queueFlags & VK_QUEUE_TRANSFER_BIT ) &&
                     ( ( queueFamilyProperties.queueFlags & VK_QUEUE_GRAPHICS_BIT ) == 0 ) &&
                     ( ( queueFamilyProperties.queueFlags & VK_QUEUE_COMPUTE_BIT ) == 0 ) )
                {
                    indices.TransferFamily = i;
                    break;
                }
            }
        }

        for ( uint32_t i = 0; i < (uint32_t)m_QueueFamilyProperties.size(); i++ )
        {
            if ( ( flags & VK_QUEUE_COMPUTE_BIT ) && !indices.ComputeFamily )
            {
                if ( m_QueueFamilyProperties[i].queueFlags & VK_QUEUE_COMPUTE_BIT )
                    indices.ComputeFamily = i;
            }

            if ( ( flags & VK_QUEUE_TRANSFER_BIT ) && !indices.TransferFamily )
            {
                if ( m_QueueFamilyProperties[i].queueFlags & VK_QUEUE_TRANSFER_BIT )
                    indices.TransferFamily = i;
            }

            if ( ( flags & VK_QUEUE_GRAPHICS_BIT ) && !indices.GraphicsFamily )
            {
                if ( m_QueueFamilyProperties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT )
                    indices.GraphicsFamily = i;
            }
        }

        // Implementations without dedicated compute/transfer families (e.g. MoltenVK
        // on Apple Silicon) still fully support those operations on the graphics
        // family — fall back to it instead of leaving the index empty.
        if ( ( flags & VK_QUEUE_COMPUTE_BIT ) && !indices.ComputeFamily )
            indices.ComputeFamily = indices.GraphicsFamily;
        if ( ( flags & VK_QUEUE_TRANSFER_BIT ) && !indices.TransferFamily )
            indices.TransferFamily = indices.GraphicsFamily;

        return indices;
    }

    VkFormat VulkanPhysicalDevice::FindDepthFormat() const
    {
        std::array<VkFormat, 5> depthFormats = { VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D32_SFLOAT,
                                                 VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT,
                                                 VK_FORMAT_D16_UNORM };

        for ( auto& format : depthFormats )
        {
            VkFormatProperties formatProps;
            vkGetPhysicalDeviceFormatProperties( m_PhysicalDevice, format, &formatProps );
            if ( formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT )
                return format;
        }
        return VK_FORMAT_UNDEFINED;
    }

    namespace
    {
        VulkanLogicalDevice* EngineVulkanDevice()
        {
            return SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() ).get();
        }
    } // namespace

    VulkanBindlessTextureTable* BindlessTableIn( const std::vector<DescriptorSetLayoutRef>& layouts )
    {
        const VulkanLogicalDevice*  device = EngineVulkanDevice();
        VulkanBindlessTextureTable* table  = device != nullptr ? device->TryGetBindlessTextureTable() : nullptr;
        if ( table == nullptr || layouts.size() <= kBindlessSetIndex ||
             layouts[kBindlessSetIndex] != table->GetLayout() )
            return nullptr;
        return table;
    }
} // namespace Desert::Graphic::API::Vulkan

namespace Desert::Graphic
{
    BindlessTextureTable& GetBindlessTextureTable()
    {
        API::Vulkan::VulkanLogicalDevice* device = API::Vulkan::EngineVulkanDevice();
        DESERT_VERIFY( device != nullptr, "GetBindlessTextureTable: no engine device" );
        return device->GetBindlessTextureTable();
    }

    BindlessTextureTable* TryGetBindlessTextureTable()
    {
        API::Vulkan::VulkanLogicalDevice* device = API::Vulkan::EngineVulkanDevice();
        return device != nullptr ? device->TryGetBindlessTextureTable() : nullptr;
    }
} // namespace Desert::Graphic
