#pragma once

#include <Engine/Graphic/PipelineCacheFile.hpp>

#include <Engine/Core/Device.hpp>
#include <Engine/Graphic/API/Vulkan/DeviceCapsProbe.hpp>
#include <Engine/Graphic/Rhi/RhiSelection.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanBindlessTextureTable.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanRayTracingFunctions.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanResourceSharing.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanSamplerCache.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDeviceExtensions.hpp> // VulkanPresentationDispatch

#include <vulkan/vulkan.h>

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>

namespace Desert::Graphic::API::Vulkan
{
    class VulkanPhysicalDevice final
    {
    public:
        explicit VulkanPhysicalDevice( ProbedDevice probed );
        ~VulkanPhysicalDevice() = default;

        /// THE RAW PROBE RESULT, and the only place an absent family may be represented. `PresentFamily`
        /// used to sit here and was never assigned by anything — a fourth optional that every reader would
        /// have found empty.
        struct QueueFamilyIndices
        {
            std::optional<uint32_t> GraphicsFamily;
            std::optional<uint32_t> ComputeFamily;
            std::optional<uint32_t> TransferFamily;
        };

        /// WHAT A CREATED DEVICE IS GUARANTEED TO HAVE. Plain indices, because after CreateDevice() there
        /// is no such thing as a missing one: a physical device whose driver reports no graphics family is
        /// refused there, by name, with the families it did report. Before that refusal existed, five call
        /// sites unwrapped the optionals above — three with `.value()`, which throws
        /// `std::bad_optional_access` out of a constructor that has no handler, and two with `*`, which is
        /// undefined behaviour — and all five were asking a question device selection had already settled.
        struct ResolvedQueueFamilies
        {
            uint32_t Graphics = 0;
            uint32_t Compute  = 0;
            uint32_t Transfer = 0;
        };

        const VkPhysicalDevice& GetVulkanPhysicalDevice() const
        {
            return m_PhysicalDevice;
        }

        /// The families the device advertised, read once at construction; callers that need a family's
        /// flags read them here instead of enumerating the device a second time.
        [[nodiscard]] const std::vector<VkQueueFamilyProperties>& GetQueueFamilyProperties() const
        {
            return m_QueueFamilyProperties;
        }

        [[nodiscard]] uint32_t GetGraphicsFamily() const
        {
            DESERT_VERIFY( m_QueueFamiliesResolved,
                           "queue families read before VulkanPhysicalDevice::Create() settled them" );
            return m_ResolvedQueueFamilies.Graphics;
        }

        [[nodiscard]] uint32_t GetComputeFamily() const
        {
            DESERT_VERIFY( m_QueueFamiliesResolved,
                           "queue families read before VulkanPhysicalDevice::Create() settled them" );
            return m_ResolvedQueueFamilies.Compute;
        }

        [[nodiscard]] uint32_t GetTransferFamily() const
        {
            DESERT_VERIFY( m_QueueFamiliesResolved,
                           "queue families read before VulkanPhysicalDevice::Create() settled them" );
            return m_ResolvedQueueFamilies.Transfer;
        }

        /// The sharing every buffer and image the engine creates is made with (VulkanResourceSharing.hpp):
        /// CONCURRENT across the distinct graphics / compute / transfer families, EXCLUSIVE when there is one.
        /// Settled with the families; the reference is stable for the device's life (create infos point into it).
        [[nodiscard]] const VulkanResourceSharing& GetResourceSharing() const
        {
            DESERT_VERIFY( m_QueueFamiliesResolved,
                           "resource sharing read before VulkanPhysicalDevice::Create() settled the families" );
            return m_ResourceSharing;
        }

        VkFormat GetDepthFormat() const
        {
            return m_DepthFormat;
        }

        const auto& GetCapabilities() const
        {
            return m_Capabilities;
        }

        // The surface half of the catalog (display outputs, present modes beyond FIFO). The device is chosen
        // before any window surface exists, so the constructor's catalog lists FIFO alone; the first swapchain
        // calls this with its surface and the catalog is rebuilt from both halves, once.
        void ProbeSurface( VkSurfaceKHR surface );
        // Once a frame, on the main thread before the views begin (VulkanRendererAPI::BeginFrame): a vendor
        // runtime that refused a method after the catalog offered it (Streamline at device creation, or an
        // evaluation that faulted) changes what the device offers, so the catalog is rebuilt and published
        // (QualityState::ReplaceCatalog) - Resolve then lowers the method as refused, in the one place every
        // fallback is decided, logged and shown. Asks only the runtimes (IVulkanDeviceExtension::
        // AmendCatalogProbe) unless their answer changed.
        void RefreshRuntimeOffers();

        [[nodiscard]] const DeviceCaps& GetDeviceCaps() const
        {
            return m_DeviceCaps;
        }
        [[nodiscard]] const vkb::PhysicalDevice& GetBootstrapDevice() const
        {
            return *m_Bootstrap;
        }

        // Refuses a device whose queue families cannot carry the engine's work (by name, with counts).
        [[nodiscard]] static Common::ResultStr<std::shared_ptr<VulkanPhysicalDevice>>
        Create( ProbedDevice probed );

    private:
        VkFormat           FindDepthFormat() const;
        QueueFamilyIndices GetQueueFamilyIndices( int flags );
        // The rebuilt catalog to its readers: QualityState and EngineContext's capability copy (ProbeSurface,
        // RefreshRuntimeOffers).
        void PublishCatalog();

    private:
        VkPhysicalDevice                     m_PhysicalDevice = VK_NULL_HANDLE;
        std::vector<VkQueueFamilyProperties> m_QueueFamilyProperties;
        QueueFamilyIndices                   m_QueueFamilyIndices;
        ResolvedQueueFamilies                m_ResolvedQueueFamilies;
        bool                                 m_QueueFamiliesResolved = false;
        VulkanResourceSharing                m_ResourceSharing;

        VkFormat m_DepthFormat = VK_FORMAT_UNDEFINED;

        Engine::GpuCapabilities m_Capabilities;
        bool                       m_SurfaceProbed = false;
        VkSurfaceKHR               m_ProbedSurface = VK_NULL_HANDLE; // the surface the catalog was completed with
        // What the vendor runtimes answered when the catalog was last built (RefreshRuntimeOffers).
        struct RuntimeOffers
        {
            bool Dlss                         = false;
            bool DlssRayReconstruction        = false;
            bool DlssRefused                  = false;
            bool DlssRayReconstructionRefused = false;
            bool Xess                         = false;
            bool MetalFx                      = false;

            bool operator==( const RuntimeOffers& ) const = default;
        };
        RuntimeOffers m_RuntimeOffers;
        // The runtimes' answer alone: a CatalogProbe amended by IVulkanDeviceExtension::AmendCatalogProbe only.
        [[nodiscard]] static RuntimeOffers AskRuntimeOffers();

        std::shared_ptr<vkb::PhysicalDevice> m_Bootstrap;
        DeviceCaps                           m_DeviceCaps;

    private:
        friend class VulkanLogicalDevice;
    };

    class VulkanLogicalDevice : public Engine::Device
    {
    public:
        explicit VulkanLogicalDevice( std::shared_ptr<VulkanPhysicalDevice> physicalDevice );
        // Selects and probes the device (DeviceCapsProbe) the selection's adapter preference names, plays its
        // device profile, refuses one without the required set, creates it. VulkanRhi::CreateDevice is the caller.
        [[nodiscard]] static Common::ResultStr<std::shared_ptr<VulkanLogicalDevice>>
        Create( const RhiSelection& selection );
        // The engine's device (EngineContext) as the Vulkan device: the one accessor every Vulkan-side file uses.
        [[nodiscard]] static std::shared_ptr<VulkanLogicalDevice> Current();
        ~VulkanLogicalDevice() override;

        // Device interface implementation
        [[nodiscard]] const Engine::GpuCapabilities& GetCapabilities() const override;
        virtual void                                    WaitIdle() const override;
        [[nodiscard]] Engine::DeviceMemoryReport        QueryMemory() const override;
        [[nodiscard]] virtual std::string               GetName() const override;
        [[nodiscard]] Common::BoolResultStr             PersistPipelineCache() override;

        const auto& GetPhysicalDevice() const
        {
            return m_PhysicalDevice;
        }
        /// The present / acquire / swapchain / wait-idle entry points of this device: the loader's, or a
        /// platform runtime's proxies (Streamline manual hooking). Every such call of the engine goes through it.
        [[nodiscard]] const VulkanPresentationDispatch& GetPresentationDispatch() const
        {
            return m_Presentation;
        }

        VkDevice GetVulkanLogicalDevice() const
        {
            return m_LogicalDevice;
        }

        // ONE device-wide pipeline cache, passed to every vkCreate*Pipelines call (graphics + compute). On a
        // driver whose blob is GPU binaries it is seeded from this user's per-device file
        // (PipelineCacheFile::PlanDirectory keeps exactly that file) and written back while the app runs
        // (PersistPipelineCache) and on Destroy, so pipeline binaries are reused across runs. On MoltenVK it is
        // created empty and never persisted: its blob is shader source, and Metal's own cache keeps the binaries.
        // Filled iff DeviceCaps has AccelerationStructure (VulkanRayTracingFunctions.hpp); Complete() is the
        // check.
        [[nodiscard]] const RayTracingDeviceFunctions& GetRayTracingFunctions() const
        {
            return m_RayTracingFunctions;
        }

        VkPipelineCache GetPipelineCache() const
        {
            return m_PipelineCache;
        }

        VkQueue GetGraphicsQueue()
        {
            return m_GraphicsQueue;
        }
        VkQueue GetComputeQueue()
        {
            return m_ComputeQueue;
        }
        // FPS-DEVLOST8: for the breadcrumbs' per-queue report (one-off transfer flushes go to it).
        VkQueue GetTransferQueue()
        {
            return m_TransferQueue;
        }

        /// THE ONLY vkQueueSubmit OF THE ENGINE. A VkQueue must be externally synchronised (VUID-vkQueueSubmit-
        /// queue-parameter): two threads submitting to it at once is undefined behaviour, and the validation
        /// layer reports it as a THREADING ERROR. Uploads flush through CommandBufferAllocator from whatever
        /// thread creates the resource, while the frame submits from the main thread, so the lock lives here,
        /// with the queues, and not in either caller. Pattern of UE's FVulkanQueue (one queue, one mutex).
        [[nodiscard]] VkResult SubmitToQueue( VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits,
                                              VkFence fence ) const;
        /// vkQueuePresentKHR under the same lock: the present queue is the graphics queue.
        [[nodiscard]] VkResult PresentToQueue( VkQueue queue, const VkPresentInfoKHR& present ) const;
        /// The same lock, held by a caller whose queue calls live in code it does not own: the ImGui Vulkan
        /// backend acquires, submits and presents a detached platform window's frame itself (the layer's entry
        /// on the submit thread holds this across it), and the layer holds it across a window's rebuild or
        /// destruction (WaitQueueIdle, then the destroy). Nothing reached while holding it may call
        /// SubmitToQueue / PresentToQueue / WaitIdle -- the mutex is not recursive.
        [[nodiscard]] std::unique_lock<std::mutex> LockQueues() const;
        /// vkQueueWaitIdle on @p queue BY A CALLER THAT HOLDS LockQueues() (@p held) and keeps it across what
        /// it destroys next: the queue idles and nothing is put on it until the caller lets go, so no
        /// operation that uses the destroyed objects is pending, a present's semaphore wait included (UE:
        /// FVulkanViewport::RecreateSwapchain idles the device after the RHI thread is flushed; a fence does
        /// not cover a vkQueuePresentKHR, VUID-vkDestroySemaphore-semaphore-05149). The caller drains the
        /// submit thread before it takes the lock (VulkanFrameLoop::DrainSubmitThread, as WaitIdle does).
        /// Refused with VK_ERROR_INITIALIZATION_FAILED and no wait when @p held is not this device's queue
        /// lock; VK_ERROR_DEVICE_LOST on a lost device (nothing can be outstanding there).
        [[nodiscard]] VkResult WaitQueueIdle( VkQueue                             queue,
                                              const std::unique_lock<std::mutex>& held ) const noexcept;

        void Destroy();

        Common::ResultStr<bool> CreateDevice();

        /// This device's one sampler cache — every VkSampler of the engine comes from it (VulkanSamplerCache).
        [[nodiscard]] VulkanSamplerCache& GetSamplerCache();
        /// This device's bindless texture table: made on first use (its samplers and missing texture need the
        /// published device), released after the content and before the samplers.
        [[nodiscard]] VulkanBindlessTextureTable& GetBindlessTextureTable();
        [[nodiscard]] VulkanBindlessTextureTable* TryGetBindlessTextureTable() const
        {
            return m_Bindless.get();
        }

    private:
        // Create the device-wide VkPipelineCache. Deletes this GPU's dead files with one logged reason each
        // (PipelineCacheFile::PlanDirectory), then seeds from the kept file, which our header refuses with a
        // logged reason when it is another device's, another format's or torn. No kept file (MoltenVK) = empty
        // cache and a logged "not persisted" reason.
        void CreatePipelineCache();
        // The driver's current cache into the per-user file (atomic), unless it equals what is already there.
        Common::BoolResultStr WritePipelineCache();

    private:
        std::shared_ptr<VulkanPhysicalDevice> m_PhysicalDevice;
        VkDevice                              m_LogicalDevice;
        VkPipelineCache                       m_PipelineCache = VK_NULL_HANDLE;
        RayTracingDeviceFunctions             m_RayTracingFunctions;
        PipelineCacheFile::DeviceIdentity     m_PipelineIdentity;
        std::filesystem::path                 m_PipelineCacheFile; // empty = not persisted (reason logged)
        uint64_t                              m_PersistedPipelineHash  = 0; // of the entry on disk, 0 = none
        // Rewritten during the run, not only at a clean exit, which a crash or a kill never reaches.
        PipelineCacheFile::PersistSchedule    m_PersistSchedule{ std::chrono::seconds( 2 ) };
        // The in-run write in flight on a JobSystem worker (WQH p3: 200-290 ms of the frame it fell on - the
        // driver's serialisation and the file write; UE saves its pipeline file cache off the game thread too).
        // One at a time; joined before the exit write and the cache's destruction.
        std::future<Common::BoolResultStr>    m_PersistWrite;
        // Guards m_PersistSchedule and m_PersistWrite: PersistPipelineCache is asked by the frame and by every
        // worker whose pipeline compile lands (VulkanPipeline::Compile).
        std::mutex                            m_PersistMutex;
        std::string                           m_DeviceName;
        // Made with the device in CreateDevice, released in Destroy before vkDestroyDevice.
        std::unique_ptr<VulkanSamplerCache> m_Samplers;
        std::unique_ptr<VulkanBindlessTextureTable> m_Bindless;
        // Set after the extensions' OnDeviceCreated (AmendPresentationDispatch), back to the loader's before
        // their OnDeviceDestroying: a runtime's proxies live exactly as long as the runtime does.
        VulkanPresentationDispatch m_Presentation;

        // Whether VK_EXT_memory_budget was ENABLED on this device, not merely supported by it. Chaining
        // `VkPhysicalDeviceMemoryBudgetPropertiesEXT` into a properties query whose extension the device
        // was not created with is undefined behaviour that in practice returns silent zeros — which would
        // be read as "nothing is allocated" by the one reader whose whole purpose is to notice growth.
        bool m_MemoryBudgetEnabled = false;

        VkQueue m_GraphicsQueue;
        VkQueue m_ComputeQueue;
        VkQueue m_TransferQueue;

        /// ONE LOCK FOR ALL THREE QUEUES, not one per queue: on MoltenVK (and any device with a single
        /// family) graphics, compute and transfer are the SAME VkQueue, and vkDeviceWaitIdle requires every
        /// queue of the device to be externally synchronised at once (VUID-vkDeviceWaitIdle-device).
        mutable std::mutex m_QueueMutex;

        friend class CommandBufferAllocator;
    };
} // namespace Desert::Graphic::API::Vulkan