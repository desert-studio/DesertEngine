#pragma once

#include <Engine/Graphic/API/Vulkan/DeviceCaps.hpp>

#include <vulkan/vulkan.h>

#include <functional>

namespace Desert::Graphic::API::Vulkan
{
    // The device-level entry points acceleration structures need. The loader exports only core symbols; the
    // VK_KHR_acceleration_structure ones exist only through vkGetDeviceProcAddr on a device that ENABLED the
    // extension (asking otherwise is undefined, and some drivers hand back a stub). So the AS entries are filled
    // iff DeviceCaps carries AccelerationStructure, and GetBufferDeviceAddress iff it carries BufferDeviceAddress
    // (its own row, core 1.2, enabled whenever supported): a device that cannot trace still reads buffers by
    // address (the skin cache's streams, the GI emissive list's mesh buffers).
    struct RayTracingDeviceFunctions
    {
        PFN_vkCreateAccelerationStructureKHR           CreateAccelerationStructure           = nullptr;
        PFN_vkDestroyAccelerationStructureKHR          DestroyAccelerationStructure          = nullptr;
        PFN_vkGetAccelerationStructureBuildSizesKHR    GetAccelerationStructureBuildSizes    = nullptr;
        PFN_vkCmdBuildAccelerationStructuresKHR        CmdBuildAccelerationStructures        = nullptr;
        PFN_vkGetAccelerationStructureDeviceAddressKHR GetAccelerationStructureDeviceAddress = nullptr;
        // BLAS compaction (MEM-BUDGET5 D5): the build writes its compacted size into a query
        // (ACCELERATION_STRUCTURE_COMPACTED_SIZE), and the copy COMPACT moves it into storage of that size.
        PFN_vkCmdWriteAccelerationStructuresPropertiesKHR CmdWriteAccelerationStructuresProperties = nullptr;
        PFN_vkCmdCopyAccelerationStructureKHR             CmdCopyAccelerationStructure             = nullptr;
        // Core 1.2 (bufferDeviceAddress); loaded through the device like the rest so one table answers. Present
        // without the AS entries on a device without ray tracing: callers that only need an address test this
        // pointer, never Complete().
        PFN_vkGetBufferDeviceAddress GetBufferDeviceAddress = nullptr;

        // VK_EXT_opacity_micromap (RT-OMM-SER): filled iff DeviceCaps carries OpacityMicromap, which needs
        // AccelerationStructure. Null on every other device: a BLAS is then built without micromaps and every
        // candidate of a non-opaque segment reaches the alpha test (the catalog's RayTracingFeatures say which).
        PFN_vkCreateMicromapEXT         CreateMicromap         = nullptr;
        PFN_vkDestroyMicromapEXT        DestroyMicromap        = nullptr;
        PFN_vkGetMicromapBuildSizesEXT  GetMicromapBuildSizes  = nullptr;
        PFN_vkCmdBuildMicromapsEXT      CmdBuildMicromaps      = nullptr;

        // Every entry resolved. False on a device without AccelerationStructure, and false when a driver that
        // advertised the extension failed to resolve one (the caller logs and treats ray tracing as absent).
        [[nodiscard]] bool Complete() const;

        // Every micromap entry resolved (and Complete()). False without OpacityMicromap, or when a driver that
        // advertised it failed to resolve one: LoadRayTracingDeviceFunctions then leaves all four null.
        [[nodiscard]] bool MicromapsComplete() const;

        // The device address of @p buffer (created with SHADER_DEVICE_ADDRESS): what every AS build input names.
        [[nodiscard]] VkDeviceAddress BufferAddress( VkDevice device, VkBuffer buffer ) const
        {
            VkBufferDeviceAddressInfo info{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
            info.buffer = buffer;
            return GetBufferDeviceAddress( device, &info );
        }
    };

    // An exclusive buffer of @p size whose address a build input or a TLAS row can name.
    [[nodiscard]] inline VkBufferCreateInfo DeviceAddressBufferInfo( VkDeviceSize size, VkBufferUsageFlags usage )
    {
        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size        = size;
        info.usage       = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        return info;
    }

    // name -> entry point; vkGetDeviceProcAddr bound to the device at run time, a recorder in tests.
    using DeviceProcResolver = std::function<PFN_vkVoidFunction( const char* name )>;

    // Resolves nothing (and returns an empty table) unless caps has AccelerationStructure.
    [[nodiscard]] RayTracingDeviceFunctions LoadRayTracingDeviceFunctions( const DeviceCaps&         caps,
                                                                           const DeviceProcResolver& resolve );
} // namespace Desert::Graphic::API::Vulkan
