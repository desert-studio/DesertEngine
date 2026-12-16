#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Common/Settings/CapabilityCatalog.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Graphic/API/NeuralComputeCaps.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Desert::Engine
{
    enum class DeviceType
    {
        Unknown = 0,
        Integrated,
        Discrete,
        Virtual,
        CPU,
    };

    /**
     * @brief Static hardware capabilities of the graphics/compute device.
     *
     * This is the engine's SystemInfo: a snapshot of what the hardware can do, queried once at device
     * selection. It exists so features can ASK before they allocate instead of creating resources and
     * hoping — an SSR/GI pass that needs a blendable float target should find that out here, not from a
     * driver error three frames later.
     *
     * Deliberately kept to facts a renderer actually branches on. This struct is not a mirror of
     * VkPhysicalDeviceLimits: a field belongs here only once something reads it.
     *
     * Not `DeviceCapabilities`: wingdi.h defines that name as a macro (DeviceCapabilitiesW), so the type
     * changed its name in every TU that saw <windows.h> after this header and not before it.
     */
    struct GpuCapabilities
    {
        // --- Identity -------------------------------------------------------------------------------
        std::string Name;                              ///< Adapter name, e.g. "NVIDIA GeForce RTX 3070 Ti".
        std::string VendorName;                        ///< Decoded PCI vendor: NVIDIA / AMD / Intel / Apple.
        DeviceType  Type = DeviceType::Unknown;        ///< Discrete vs integrated — drives default quality.
        /// PCI vendor / device id and the packed driver version, as the driver reports them. Reader: the
        /// recommended-settings cache key (MakeBenchmarkCacheKey) — a new GPU or driver re-benchmarks.
        uint32_t VendorId      = 0;
        uint32_t DeviceId      = 0;
        uint32_t DriverVersion = 0;
        /// The physical device's identity across APIs (Vulkan VkPhysicalDeviceIDProperties::deviceUUID /
        /// deviceLUID): the key another runtime on the same GPU is opened by. Reader: the OIDN denoiser
        /// (Graphic/Denoise/OidnDenoiser.cpp, oidnNewDeviceByUUID), which must run on THIS GPU. All zero when the
        /// driver did not report it; DeviceLuidValid is false off Windows.
        std::array<uint8_t, 16> DeviceUuid{};
        std::array<uint8_t, 8>  DeviceLuid{};
        bool                    DeviceLuidValid = false;

        // --- Memory ---------------------------------------------------------------------------------
        /// Total device-local heap in bytes. 0 when it could not be determined. Used to decide whether the
        /// heavier screen-space passes (SSR trace + GI resolve + their ping-pong history) are affordable.
        uint64_t VideoMemory = 0;

        // --- Buffers --------------------------------------------------------------------------------
        uint64_t MaxStorageBufferSize   = 0;
        uint64_t StorageBufferAlignment = 0;

        // --- Raster / lines -------------------------------------------------------------------------
        bool  SupportsWideLines = false;
        float MaxLineWidth      = 1.0f;
        /// The device puts multisample positions at the API's standard locations (Vulkan
        /// VkPhysicalDeviceLimits::standardSampleLocations; D3D12 always). Reader: the grass coverage raster
        /// (MeshRenderer::SetGrassCoverageSamples), whose shader states the standard positions.
        bool StandardSampleLocations = false;
        bool  SupportsAnisotropy = false;
        /// VK fillModeNonSolid: wireframe (VK_POLYGON_MODE_LINE) pipelines. Independent from wideLines —
        /// MoltenVK supports non-solid fill but NOT wide lines.
        bool SupportsNonSolidFill = false;

        // --- Texture / attachment limits ------------------------------------------------------------
        uint32_t MaxTexture2DSize      = 0;
        uint32_t MaxTextureArrayLayers = 0;
        uint32_t MaxColorAttachments   = 0; ///< The deferred G-buffer needs 4 + depth; RSM mirrors it.
        /// VkPhysicalDeviceLimits::maxComputeSharedMemorySize: the bytes of shared (Workgroup) memory one compute
        /// workgroup may declare. Vulkan guarantees 16 KiB; desktop GPUs give 32-64 KiB, Apple 32 KiB. Reader:
        /// VulkanShader::Reflect, which refuses a compute program above it by name (the driver does not have to).
        uint32_t MaxComputeSharedMemorySize = 0;
        /// VK textureCompressionBC: the BC1..BC7 block-compressed formats, as a DEVICE FEATURE.
        ///
        /// NOT the same question as BC7's sampled bit in vkGetPhysicalDeviceFormatProperties, which
        /// describes the PHYSICAL device and answers "could this driver do it"; this one says the feature
        /// was asked for on the logical device we actually created, which is what the spec requires
        /// before a BC image may exist. On MoltenVK the two
        /// diverge silently in the dangerous direction -- a BC7 image creates, uploads and samples
        /// correctly on a device that never enabled the feature, and neither the driver nor validation
        /// layer 1.4.350.1 says a word (measured 2026-09-23). A driver that enforces it would refuse,
        /// and nothing on this machine would have warned us first.
        bool SupportsTextureCompressionBC = false;

        // --- Indirect draws (GPU-DRIVEN; read only by GpuDriven::SelectIndirectSubmission) --------------
        /// VK multiDrawIndirect: one vkCmdDrawIndexedIndirect with drawCount > 1 (an IndirectGroup in one call).
        bool SupportsMultiDrawIndirect = false;
        /// VkPhysicalDeviceLimits::maxDrawIndirectCount: the most records one indirect call may name (65535 on
        /// KosmicKrisp, 2^30 on MoltenVK); a longer IndirectGroup is split into several calls at this count.
        uint32_t MaxDrawIndirectCount = 1;
        /// VK drawIndirectCount (1.2 core, VK_KHR_draw_indirect_count below): vkCmdDrawIndexedIndirectCount, the
        /// draw count read from a GPU buffer (RENDER-JOB-CPU-3: a compacted bin,
        /// Renderer::RenderMeshIndirectCount).
        bool SupportsDrawIndirectCount = false;
        /// VK shaderDrawParameters (1.1 core): gl_DrawIDARB / gl_BaseInstanceARB in the vertex stage - how a
        /// compacted bin's draw finds its draw row (Common/GpuInstanceDrawRow.glslh).
        bool SupportsShaderDrawParameters = false;

        // --- Feature flags the renderer branches on -------------------------------------------------
        bool SupportsTimestampQueries    = false; ///< GPU-side profiling; the profiler is CPU-only without it.
        /// Nanoseconds per timestamp tick — the factor that turns a query delta into real time. Read by
        /// the GPU profiler and by nothing else; it is 1.0 on MoltenVK (Metal counts in nanoseconds
        /// already) and e.g. 38.4 on some AMD parts, so a profiler that assumes either is wrong somewhere.
        float TimestampPeriodNs = 0.0f;
        /// Sampling + blending into 32-bit float colour targets. Every screen-space pass that accumulates
        /// (SSR trace/resolve, GI resolve, bloom) writes RGBA32F, so this gates them.
        bool SupportsFloatRenderTargets = false;

        /// bufferDeviceAddress (core 1.2, its own DeviceCaps row, enabled whenever supported - independent of
        /// ray tracing): mesh buffers are addressable and the GI emissive light list can be built for either
        /// tracer. Readers: SurfaceCache (whether to build the list) and DesertCtl `state device`.
        bool SupportsBufferDeviceAddress = false;

        /// shaderInt64 + shaderBufferInt64Atomics + fragmentStoresAndAtomics (DeviceCaps rows): the fragment stage
        /// atomic-maxes a 64-bit (depth, id) word into a storage buffer. Reader: SceneRenderer's grass visibility
        /// buffer (GRASS-VIS), which is refused by name without it and the grass keeps the G-buffer path.
        bool SupportsVisibilityBuffer64 = false;

        // --- Ray tracing hidden by the machine (NO-RT) ------------------------------------------------
        /// machine.json "HideRayTracing": the backend probed this device as one without ray tracing (Catalog
        /// RayTracingModes = None), so `rt` reads "hidden" rather than "off". Readers: the start-up log and
        /// DesertCtl `state device` only; nothing branches on it - every consumer reads the Catalog, as on a card
        /// without ray tracing.
        bool RayTracingHidden = false;

        // --- Neural-network compute (NN-RUNTIME) ------------------------------------------------------
        /// fp16 / int8 / 16- and 8-bit storage, subgroup size range, push-constant and shared-memory limits,
        /// cooperative-matrix shapes, and the kernel path the NN layer runs (coopmat fp16 / fp16 / fp32), chosen
        /// once by the backend. Readers: the NN layer (kernel selection) and the editor's control channel.
        NeuralComputeCaps Neural;

        // --- The selectable lists (SCAL1) -------------------------------------------------------------
        /// What this device OFFERS per quality setting — AA methods, upscalers, RT modes, MSAA counts,
        /// anisotropy levels, display outputs, present modes, compression families, async compute, timing.
        /// The only source every selector and Scalability::Resolve read; filled once by the backend
        /// (Vulkan: BuildCapabilityCatalog over a CatalogProbe) and immutable for the device's life. The
        /// facts above stay for the code that branches on them; a list here replaces every use-time support
        /// check for a CHOICE (the swapchain's present-mode walk, the panel's MSAA trim, SceneRenderer's
        /// sample clamp). Each list names its reader in CapabilityCatalog.hpp.
        Common::Scalability::CapabilityCatalog Catalog;

        [[nodiscard]] bool IsDiscrete() const
        {
            return Type == DeviceType::Discrete;
        }
    };

    /**
     * @brief The device INTROSPECTION layer — what the hardware is and what it can do.
     *
     * Scope is intentionally narrow, and the split is the point:
     *   - this interface       — capabilities, identity, whole-device synchronization;
     *   - Graphic::Renderer    — command submission (render passes, draws, dispatches);
     *   - the resource classes — creation (Framebuffer::Create, Image::Create, GraphicsPipeline::Create...).
     *
     * Resource creation deliberately does NOT live here. UE's FDynamicRHI owns it and grows to hundreds of
     * virtuals as a result; this engine follows the Godot/bgfx shape instead, where each resource type owns
     * its own factory. Adding RHICreate*-style methods here would duplicate those factories, not replace
     * them. If a caller needs to know whether something is possible, it asks GetCapabilities(); if it needs
     * to make something, it asks that resource's Create().
     */
    /**
     * @brief ONE MEMORY HEAP AS THE DRIVER SEES IT RIGHT NOW. A reading, not a capability.
     *
     * WHY IT IS NOT A FIELD OF `GpuCapabilities`. That struct's own header says it is "a snapshot of
     * what the hardware can do, queried once at device selection" — and the Vulkan specification calls
     * the two numbers below *"a rough estimate"* that is *"not invariant"*. Putting a non-invariant
     * reading in the struct everybody treats as constant is how a stale number becomes a budget: a
     * caller reads `VideoMemory` (which IS invariant and stays there) and `Usage` from the same place
     * and has no way to tell that one of them is hours old.
     *
     * `Budget` is what the implementation is willing to let this process hold, which on Metal is
     * `recommendedMaxWorkingSetSize` and is SMALLER than `Size` — measured here, 11.84 GiB of a 16 GiB
     * heap. A detector that compared usage against `Size` would report 26 % head-room that does not
     * exist.
     */
    struct DeviceMemoryHeap
    {
        uint64_t Size        = 0; ///< the heap's total size; invariant
        uint64_t Budget      = 0; ///< what the implementation will let us hold; 0 when unknown
        uint64_t Usage       = 0; ///< estimated bytes this process holds in this heap; 0 when unknown
        bool     DeviceLocal = false;
    };

    /**
     * @brief The whole device-memory reading, with an explicit "the driver would not say".
     *
     * `BudgetKnown` is false when `VK_EXT_memory_budget` is absent, and then every `Budget`/`Usage`
     * above is 0 and means NOTHING. The flag exists because the two states must not print the same
     * number: an empty device and a device that declined to answer are different facts, and the
     * delivery contract's §1.4 is exactly about not letting them share a representation. `Heaps`
     * is still filled in that case — heap sizes come from core Vulkan and are always available.
     */
    struct DeviceMemoryReport
    {
        bool                          BudgetKnown = false;
        std::vector<DeviceMemoryHeap> Heaps;

        /// Sum of `Usage` over device-local heaps. Meaningless, and must not be printed, when
        /// `BudgetKnown` is false.
        [[nodiscard]] uint64_t DeviceLocalUsage() const
        {
            uint64_t total = 0;
            for ( const DeviceMemoryHeap& heap : Heaps )
                if ( heap.DeviceLocal )
                    total += heap.Usage;
            return total;
        }

        /// Sum of `Budget` over device-local heaps. Same caveat.
        [[nodiscard]] uint64_t DeviceLocalBudget() const
        {
            uint64_t total = 0;
            for ( const DeviceMemoryHeap& heap : Heaps )
                if ( heap.DeviceLocal )
                    total += heap.Budget;
            return total;
        }
    };

    class Device
    {
    public:
        virtual ~Device() = default;

        /**
         * @brief Returns the device's hardware capabilities.
         */
        [[nodiscard]] virtual const GpuCapabilities& GetCapabilities() const = 0;

        /**
         * @brief Wait for all device operations to complete.
         */
        virtual void WaitIdle() const = 0;

        /**
         * @brief Ask the driver, NOW, how much device memory this process holds.
         *
         * RE-QUERIED BY EVERY CALLER, CACHED BY NOBODY, and that is a property of this signature rather
         * than a rule in a comment: it returns by value and the interface offers no getter for "the last
         * reading", so there is nothing to go stale. The Vulkan specification's words for the numbers it
         * carries are *"a rough estimate"* and *"not invariant"* — a cached estimate of a non-invariant
         * quantity is not a cheaper measurement, it is a different and wrong one.
         *
         * Costs one `vkGetPhysicalDeviceMemoryProperties2` (measured on this machine at well under the
         * cost of a single draw submission), so a per-frame caller is the intended one.
         */
        [[nodiscard]] virtual DeviceMemoryReport QueryMemory() const = 0;

        /**
         * @brief Platform/API specific name of the device.
         */
        [[nodiscard]] virtual std::string GetName() const = 0;

        /**
         * @brief Write the driver's pipeline cache to disk if pipelines were built since the last write.
         * Called once per frame and by the thread whose pipeline compile lands (thread-safe); throttled
         * inside, so a run that is killed keeps what it had built a moment earlier instead of only what a
         * clean exit would have written.
         */
        [[nodiscard]] virtual Common::BoolResultStr PersistPipelineCache() = 0;

        // Fallible by design: a device without the engine's required feature set is REFUSED here, and the
        // error names what it lacks (Vulkan: DeviceCaps::CheckRequired). The caller decides how to stop.
        [[nodiscard]] static Common::ResultStr<std::shared_ptr<Device>> Create();
    };

} // namespace Desert::Engine
