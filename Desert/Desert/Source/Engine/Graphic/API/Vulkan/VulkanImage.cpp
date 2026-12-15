#include <Engine/Graphic/API/Vulkan/VulkanImage.hpp>
#include <Engine/Graphic/API/Vulkan/CommandBufferAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanGpuBatch.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanContext.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanAllocator.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUtils/VulkanHelper.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanDevice.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanSamplerCache.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanRenderer.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanFrameLoop.hpp>
#include <Engine/Graphic/API/Vulkan/VulkanUploadRing.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Graphic/PixelPack.hpp> // the one packer this and the swapchain readback share
#include <Engine/Graphic/RenderConfig.hpp>

#include <Common/Settings/MachineSettings.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <limits>
#include <optional>

namespace Desert::Graphic::API::Vulkan
{
    namespace
    {
        // The clear value of a UINT/SINT image is read as integers; every other colour format reads floats.
        bool IsIntegerColourFormat( VkFormat format )
        {
            switch ( format )
            {
                case VK_FORMAT_R8_UINT:
                case VK_FORMAT_R8_SINT:
                case VK_FORMAT_R8G8_UINT:
                case VK_FORMAT_R8G8B8A8_UINT:
                case VK_FORMAT_R8G8B8A8_SINT:
                case VK_FORMAT_R16_UINT:
                case VK_FORMAT_R16_SINT:
                case VK_FORMAT_R16G16_UINT:
                case VK_FORMAT_R16G16B16A16_UINT:
                case VK_FORMAT_R32_UINT:
                case VK_FORMAT_R32_SINT:
                case VK_FORMAT_R32G32_UINT:
                case VK_FORMAT_R32G32B32A32_UINT:
                case VK_FORMAT_R32G32B32A32_SINT:
                    return true;
                default:
                    return false;
            }
        }

        // THE ONE WAY A ONE-OFF IMAGE COMMAND BUFFER LEAVES THIS FILE (FPS-CPU-3; UE's deferred texture upload
        // and RHI upload batching: the loading thread never sleeps on the GPU). Submitted on the graphics queue
        // and NOT waited for. Every reader of the image is a later submission on that queue, so submission order
        // plus the barriers the caller recorded is the whole dependency: TransitionLayout takes the stage and
        // access of the layout being left (ALL_COMMANDS for a read-only or GENERAL image, so a frame still
        // sampling it finishes first) and of the layout being entered (ALL_COMMANDS / SHADER_READ for a sampled
        // image). A reader on another queue waits the upload timeline on the GPU (CommandBufferAllocator::
        // NewestUploadSync: FlushOneShot, VulkanFrameLoop::ExecuteFrame). @p staging, when there is one, is
        // released once its upload timeline value is seen reached (CommandBufferAllocator::CollectFinished; the
        // submission is queued on the submit thread and this returns at once); on a refused submit it is
        // released at once, since nothing reads it. Also how a begun buffer is handed back
        // on an error path: empty, it costs one submit and no wait (the blocking flush it replaced waited the
        // whole queue ahead of it for nothing).
        Common::BoolResultStr SubmitWithoutWait( const VkCommandBuffer cmd, VulkanAllocator* const allocator = nullptr,
                                                 const VkBuffer      staging      = VK_NULL_HANDLE,
                                                 const VmaAllocation stagingAlloc = nullptr )
        {
            std::function<void()> release;
            if ( staging != VK_NULL_HANDLE )
                release = [allocator, staging, stagingAlloc]
                { allocator->RT_ReleaseStaging( staging, stagingAlloc, Common::MakeSuccess( VK_SUCCESS ) ); };
            return CommandBufferAllocator::GetInstance().RT_SubmitGraphicThenRelease( cmd, std::move( release ) );
        }
    } // namespace

    namespace Utils
    {
        static VkImageLayout GetDefaultLayout( Core::Formats::ImageFormat format, Core::Formats::ImageProperties props )
        {
            if ( props & Core::Formats::Storage ) return VK_IMAGE_LAYOUT_GENERAL;
            if ( Graphic::Utils::IsDepthFormat( format ) ) return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        // Where a sampler's filtering comes from.
        enum class SamplerFilterPolicy
        {
            // Follow the global Scene Settings texture filter (RenderConfig) — ordinary textures, whose
            // filtering IS a user quality preference.
            Global,
            // Always LINEAR with REPEAT addressing, whatever the user picked. For volumes whose
            // interpolation is part of the algorithm: with "Nearest" selected for texture quality, a
            // trilinearly-sampled noise volume would render as visible voxels instead of a smooth field.
            AlwaysLinear
        };

        // A 2D image follows the user's filter unless it declared its interpolation algorithmic
        // (Core::Formats::AlgorithmicLinear) — then it is a volume's sampler: LINEAR, REPEAT, always.
        static SamplerFilterPolicy FilterPolicyOf( Core::Formats::ImageProperties properties )
        {
            return ( properties & Core::Formats::AlgorithmicLinear ) ? SamplerFilterPolicy::AlwaysLinear
                                                                     : SamplerFilterPolicy::Global;
        }

        static VkSamplerAddressMode AddressModeOf( Core::Formats::SamplerWrap wrap )
        {
            switch ( wrap )
            {
                case Core::Formats::SamplerWrap::Repeat:
                    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
                case Core::Formats::SamplerWrap::Clamp:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case Core::Formats::SamplerWrap::Mirror:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            }
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }

        // @p slot is the material slot's state (Core::Formats::SamplerState); the default state is exactly
        // the REPEAT/global-filter sampler every image carries, so an image's own sampler and a slot's
        // default one are the same VkSamplerCreateInfo.
        static VkSamplerCreateInfo SamplerCreateInfo( SamplerFilterPolicy                policy,
                                                      const Core::Formats::SamplerState& slot = {} )
        {
            // The machine's global filter (Common::Settings::MachineSettings, pushed into RenderConfig by
            // SceneRenderer): Nearest | Bilinear (linear, nearest mip) | Trilinear | Anisotropic.
            using FM               = Common::Settings::TextureFilter;
            const bool forceLinear = policy == SamplerFilterPolicy::AlwaysLinear;
            const int  mode        = Graphic::RenderConfig::TextureFilter();
            // Filter and mip mode from the one derivation a graph entry reading this image also names; a material
            // slot that asks for Nearest (Core::Formats::SamplerState) samples nearest whatever the global filter.
            const RDG::SamplerDesc    desc    = forceLinear ? VolumeSampler() : GlobalTextureFilterSampler();
            const bool                nearest = !forceLinear && ( desc.MinFilter == RDG::SamplerFilter::Nearest ||
                                                   slot.Filter == Core::Formats::SamplerFilter::Nearest );
            const VkFilter            filter  = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            const VkSamplerMipmapMode mipMode = desc.MipMode == RDG::SamplerMipMode::Linear
                                                     ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                     : VK_SAMPLER_MIPMAP_MODE_NEAREST;

            // Anisotropy: the resolved level, used as is — Scalability::Resolve already narrowed it to
            // CapabilityCatalog::AnisotropyLevels, which is {1} on a device without samplerAnisotropy, so a
            // level above 1 means the device runs it. Never for a volume: anisotropic filtering of a 3D noise
            // field buys nothing and is not guaranteed for VK_IMAGE_TYPE_3D.
            const int  anisoLevel = Graphic::RenderConfig::AnisotropyLevel();
            const bool useAniso =
                 !forceLinear && !nearest && mode == static_cast<int>( FM::Anisotropic ) && anisoLevel > 1;
            const float maxAniso = useAniso ? static_cast<float>( anisoLevel ) : 1.0f;

            const VkSamplerCreateInfo info = { .sType                   = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                               .pNext                   = nullptr,
                                               .flags                   = 0,
                                               .magFilter               = filter,
                                               .minFilter               = filter,
                                               .mipmapMode              = mipMode,
                                               .addressModeU            = AddressModeOf( slot.WrapU ),
                                               .addressModeV            = AddressModeOf( slot.WrapV ),
                                               .addressModeW            = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                               .mipLodBias              = 0.0f,
                                               .anisotropyEnable        = useAniso ? VK_TRUE : VK_FALSE,
                                               .maxAnisotropy           = maxAniso,
                                               .compareEnable           = VK_FALSE,
                                               .compareOp               = VK_COMPARE_OP_NEVER,
                                               .minLod                  = 0.0f,
                                               .maxLod                  = 100.0f,
                                               .borderColor             = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
                                               .unnormalizedCoordinates = VK_FALSE };

            // Guard the promise, not the branch: everything above is derived from several variables, and
            // a later edit that reintroduces the global filter into this path would otherwise be found
            // only by looking at a voxelised sky.
            if ( forceLinear )
            {
                DESERT_VERIFY( slot == Core::Formats::SamplerState{}, "A volume sampler takes no slot state" );
                DESERT_VERIFY( info.magFilter == VK_FILTER_LINEAR && info.minFilter == VK_FILTER_LINEAR &&
                                    info.addressModeU == VK_SAMPLER_ADDRESS_MODE_REPEAT &&
                                    info.addressModeV == VK_SAMPLER_ADDRESS_MODE_REPEAT &&
                                    info.addressModeW == VK_SAMPLER_ADDRESS_MODE_REPEAT,
                               "A volume sampler must be LINEAR/REPEAT regardless of the texture filter" );
            }

            return info;
        }

        // The engine device's sampler for this state (VulkanSamplerCache: one VkSampler per distinct state, owned
        // by the device — an image or a slot only points at it). A refusal here is the device running out of
        // samplers or a create info the cache cannot key, never a state to paper over.
        static VkSampler AcquireSampler( SamplerFilterPolicy policy, const Core::Formats::SamplerState& slot = {} )
        {
            const Common::ResultStr<VkSampler> sampler =
                 EngineSamplerCache().Acquire( SamplerCreateInfo( policy, slot ) );
            DESERT_VERIFY( sampler.IsSuccess(), "{}", sampler.IsSuccess() ? std::string{} : sampler.GetError() );
            return sampler.GetValue();
        }

        static VkImageView CreateView( VkDevice device, VkImage image, VkFormat format, VkImageAspectFlags aspect, 
                                       VkImageViewType type, uint32_t layerCount, uint32_t mipCount, uint32_t baseMip = 0 )
        {
            VkImageViewCreateInfo info = {
                 .sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                 .image            = image,
                 .viewType         = type,
                 .format           = format,
                 .subresourceRange = { .aspectMask     = aspect,
                                       .baseMipLevel   = baseMip,
                                       .levelCount     = mipCount,
                                       .baseArrayLayer = 0,
                                       .layerCount     = layerCount } };

            VkImageView view;
            VK_CHECK_RESULT( vkCreateImageView( device, &info, nullptr, &view ) );
            return view;
        }

        static const void* GetPixelDataPtr( const Core::Formats::ImagePixelData& data )
        {
            if ( auto uchar = std::get_if<std::vector<unsigned char>>( &data ) ) return uchar->data();
            if ( auto f32   = std::get_if<std::vector<float>>( &data ) )        return f32->data();
            if ( auto b     = std::get_if<std::byte*>( &data ) )                return *b;
            return nullptr;
        }
    }

    VkFormat GetImageVulkanFormat( const Core::Formats::ImageFormat& format )
    {
        // DEPTH24STENCIL8 is the one entry the table cannot answer on its own — it means "whatever packed
        // depth+stencil format this physical device picked". Everything else is fixed, so the device is
        // only consulted when it actually has a say.
        const VkFormat deviceDepthFormat =
             format == Core::Formats::ImageFormat::DEPTH24STENCIL8
                  ? SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )
                         ->GetPhysicalDevice()
                         ->GetDepthFormat()
                  : VK_FORMAT_UNDEFINED;

        return Utils::GetVulkanFormat( format, deviceDepthFormat );
    }

    VkFormat GetImageVulkanFormat( const Core::Formats::ImageFormat&      format,
                                   const Core::Formats::TextureColorSpace space )
    {
        if ( space != Core::Formats::TextureColorSpace::SRGB )
            return GetImageVulkanFormat( format );
        switch ( format )
        {
            case Core::Formats::ImageFormat::RGBA8F:
                return VK_FORMAT_R8G8B8A8_SRGB;
            case Core::Formats::ImageFormat::BGRA8F:
                return VK_FORMAT_B8G8R8A8_SRGB;
            case Core::Formats::ImageFormat::BC7_UNORM:
                return VK_FORMAT_BC7_SRGB_BLOCK;
            default:
                return VK_FORMAT_UNDEFINED;
        }
    }

    void IVulkanImage::DropGraphTexture()
    {
        if ( !m_GraphTexture )
            return;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): only the Vulkan API makes Vulkan images
        if ( auto* api = dynamic_cast<VulkanRendererAPI*>( Renderer::GetInstance().GetRendererAPI() ) )
            api->RetireGraphTexture( std::move( m_GraphTexture ) );
        m_GraphTexture.reset(); // no renderer (shut down): no frame is in flight
    }

    // --- VulkanImage2D ---

    namespace
    {
        // Monotonic over the process, so a generation never names two (view, sampler) pairs. Main thread
        // creates images, but an atomic costs nothing here and keeps the rule independent of that.
        uint64_t NextResourceGeneration()
        {
            static std::atomic<uint64_t> s_Next{ 0 };
            return ++s_Next;
        }
    } // namespace

    VulkanImage2D::VulkanImage2D( const Core::Formats::Image2DSpecification& spec ) : m_Specification( spec ) {}
    VulkanImage2D::~VulkanImage2D()
    {
        Release();
    }
    Common::BoolResultStr VulkanImage2D::Invalidate() { return RT_Invalidate(); }
    Common::BoolResultStr VulkanImage2D::RT_Invalidate() { Release(); return CreateResource(); }

    Common::BoolResultStr VulkanImage2D::Release()
    {
        // A recorded upload still owed goes with the image: its slice retires once the batches that already copied
        // out of it have finished (they keep their own lease).
        m_PendingUpload.reset();
        DropGraphTexture(); // its views name the VkImage released below
        if ( m_BindlessSlot.IsValid() )
        {
            // The slot names the view released below; the table reuses it only after the frames in flight.
            if ( BindlessTextureTable* table = TryGetBindlessTextureTable() )
                table->Release( m_BindlessSlot );
            m_BindlessSlot = {};
        }
        if ( !m_Resource.Image ) return BOOLSUCCESS;
        // CPU-RDG-PREPARE: a released view is a new generation, so a prepare skipped by revision cannot keep it.
        m_ResourceGeneration = NextResourceGeneration();
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();
        if ( m_EncodedView != VK_NULL_HANDLE )
            m_MipViews.push_back( m_EncodedView ); // destroyed with the other extra views, on the same queue
        allocator->RT_DestroyImage( m_Resource.Image, m_Resource.Allocation, m_Resource.ImageView, m_MipViews );
        m_Resource = {};
        m_MipViews.clear();
        m_EncodedView = VK_NULL_HANDLE;
        m_IsLoaded    = false;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::SetData( const Core::Formats::ImagePixelData& data )
    {
        // Stream new pixels into the already-allocated image (single-mip, sampled). Same staging-upload +
        // synchronous flush as CreateResource, but the VkImage / view / sampler / descriptor stay put — so
        // callers holding the Image2D* (e.g. Render2D's per-texture executor, video playback) keep working.
        if ( !m_IsLoaded || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeError<bool>( "Image2D::SetData on an uninitialised image" );
        if ( m_Specification.ArrayLayers > 0 )
            return Common::MakeError<bool>(
                 "Image2D::SetData on a 2D array; an array is filled by CopyLayersFrom" );
        if ( !Core::Formats::HasData( data ) )
            return Common::MakeError<bool>( "Image2D::SetData with empty pixel data" );

        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                              ->GetVulkanAllocator()
                              .get();

        const uint64_t size = Core::Formats::CalculateImageSize( m_Specification.Width, m_Specification.Height,
                                                                 m_Specification.Format );
        const VkImageLayout finalLayout =
             Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );

        VkBuffer           staging;
        VmaAllocation      stagingAlloc;
        VkBufferCreateInfo bInfo = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                     .size  = size,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
        // ASKED, NOT ASSUMED — the same correction as the command buffer below. GetValue() on a failed
        // result hands back a default-constructed VmaAllocation (null), which the map would then refuse
        // and the upload would silently carry no pixels.
        const auto stagingResult =
             allocator->RT_AllocateBuffer( "SetDataStaging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
        if ( !stagingResult.IsSuccess() )
            return Common::MakeFormattedError<bool>( "Image2D::SetData: {} byte staging buffer failed: {}", size,
                                                     stagingResult.GetError() );
        stagingAlloc = stagingResult.GetValue();

        {
            MappedMemory staged = allocator->MapMemory( stagingAlloc );
            const auto   wrote  = staged.Write( Utils::GetPixelDataPtr( data ), static_cast<size_t>( size ) );
            if ( !wrote.IsSuccess() )
            {
                allocator->RT_DestroyBuffer( staging, stagingAlloc );
                return Common::MakeFormattedError<bool>( "Image2D::SetData: {}", wrote.GetError() );
            }
        }

        // ASKED, NOT ASSUMED. GetValue() on a failed result hands back a default-constructed
        // VkCommandBuffer — VK_NULL_HANDLE — and every vkCmd* below would then be undefined behaviour
        // rather than a no-op. The allocator can now refuse (a lost device), so the question is live.
        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<bool>( "SetData: no command buffer: {}", cmdAlloc.GetError() );
        }
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // The tracked layout (SHADER_READ_ONLY after the first upload) is the transition source.
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
        const VkBufferImageCopy copy = { .bufferOffset      = 0,
                                         .bufferRowLength   = 0,
                                         .bufferImageHeight = 0,
                                         .imageSubresource  = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                .mipLevel       = 0,
                                                                .baseArrayLayer = 0,
                                                                .layerCount     = 1 },
                                         .imageOffset       = { 0, 0, 0 },
                                         .imageExtent = { m_Specification.Width, m_Specification.Height, 1 } };
        vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy );
        TransitionLayout( cmd, finalLayout );

        // NOT WAITED FOR (FPS-CPU-3): the editor cloud canvases and a stale landscape tile re-upload while the
        // frame runs; the pixels are in the staging copy already, so nothing on the CPU needs the copy done.
        const auto submitted = SubmitWithoutWait( cmd, allocator, staging, stagingAlloc );
        if ( !submitted.IsSuccess() )
            return Common::MakeFormattedError<bool>( "Image2D '{}': SetData upload not submitted: {}",
                                                     m_Specification.Tag, submitted.GetError() );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::RecordSetData( GpuBatch&                            batch,
                                                        const Core::Formats::ImagePixelData& data )
    {
        if ( !m_IsLoaded || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeError<bool>( "Image2D::RecordSetData on an uninitialised image" );
        if ( m_Specification.ArrayLayers > 0 )
            return Common::MakeError<bool>(
                 "Image2D::RecordSetData on a 2D array; an array is filled by CopyLayersFrom" );
        if ( !Core::Formats::HasData( data ) )
            return Common::MakeError<bool>( "Image2D::RecordSetData with empty pixel data" );
        auto* const cmd = RecordingBuffer( batch );
        if ( cmd == VK_NULL_HANDLE )
            return Common::MakeError<bool>( "Image2D::RecordSetData into a batch that was already submitted" );

        auto* allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                               ->GetVulkanAllocator()
                               .get();
        const uint64_t size = Core::Formats::CalculateImageSize( m_Specification.Width, m_Specification.Height,
                                                                 m_Specification.Format );

        VkBuffer                 staging = VK_NULL_HANDLE;
        const VkBufferCreateInfo bInfo   = { .sType                 = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                             .pNext                 = nullptr,
                                             .flags                 = 0,
                                             .size                  = size,
                                             .usage                 = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                             .sharingMode           = VK_SHARING_MODE_EXCLUSIVE,
                                             .queueFamilyIndexCount = 0,
                                             .pQueueFamilyIndices   = nullptr };
        const auto               stagingResult =
             allocator->RT_AllocateBuffer( "RecordSetDataStaging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
        if ( !stagingResult.IsSuccess() )
            return Common::MakeFormattedError<bool>( "Image2D::RecordSetData: {} byte staging buffer failed: {}",
                                                     size, stagingResult.GetError() );
        auto* const stagingAlloc = stagingResult.GetValue();
        {
            MappedMemory staged = allocator->MapMemory( stagingAlloc );
            const auto   wrote  = staged.Write( Utils::GetPixelDataPtr( data ), static_cast<size_t>( size ) );
            if ( !wrote.IsSuccess() )
            {
                allocator->RT_DestroyBuffer( staging, stagingAlloc );
                return Common::MakeFormattedError<bool>( "Image2D::RecordSetData: {}", wrote.GetError() );
            }
        }
        // The staging copy belongs to the batch from here: it is released when the batch is (after the GPU).
        // (A null owner whose deleter is the release: shared_ptr calls it on the null pointer it owns.)
        batch.Retain( std::shared_ptr<const void>( nullptr, [allocator, staging, stagingAlloc]( const void* )
                                                   { allocator->RT_DestroyBuffer( staging, stagingAlloc ); } ) );

        // Write-after-read on the previous frame's readers (any shader stage, earlier on the queue), then the
        // copy, then visible to every shader that reads it after this batch.
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT );
        const VkBufferImageCopy copy = { .bufferOffset      = 0,
                                         .bufferRowLength   = 0,
                                         .bufferImageHeight = 0,
                                         .imageSubresource  = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                .mipLevel       = 0,
                                                                .baseArrayLayer = 0,
                                                                .layerCount     = 1 },
                                         .imageOffset       = { 0, 0, 0 },
                                         .imageExtent = { m_Specification.Width, m_Specification.Height, 1 } };
        vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy );
        TransitionLayout( cmd, Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties ),
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::CreateResource()
    {
        auto vkDevice = SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )->GetVulkanLogicalDevice();
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();

        m_Resource.Format = GetImageVulkanFormat( m_Specification.Format, m_Specification.ColorSpace );
        if ( m_Resource.Format == VK_FORMAT_UNDEFINED )
            return Common::MakeFormattedError<bool>(
                 "image '{}' is marked sRGB and its format {} has no sRGB variant", m_Specification.Tag,
                 static_cast<uint32_t>( m_Specification.Format ) );
        m_Resource.MipLevels  = m_Specification.Mips;
        m_Resource.LayerCount = std::max( 1u, m_Specification.ArrayLayers );
        m_Resource.Layout     = VK_IMAGE_LAYOUT_UNDEFINED;

        // A 2D ARRAY is filled by CopyLayersFrom and by nothing else (Image2DSpecification::ArrayLayers): the
        // upload below writes one layer, and an array that took `Data` would leave every other layer undefined.
        const bool isArray = m_Specification.ArrayLayers > 0;
        if ( isArray &&
             ( Core::Formats::HasData( m_Specification.Data ) || !m_Specification.MipLevels.empty() ||
               m_Specification.Samples > 1 || m_Specification.Usage == Core::Formats::Image2DUsage::Attachment ) )
            return Common::MakeFormattedError<bool>(
                 "Image2D '{}' is a {}-layer array and supplies pixel data, a mip table, multisampling or "
                 "attachment usage; an array is a sampled image filled by CopyLayersFrom.",
                 m_Specification.Tag, m_Specification.ArrayLayers );
        const VkImageViewType viewType = isArray ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;

        const bool zeroOnCreate = m_Specification.InitialContent == Core::Formats::ImageInitialContent::Zero;
        if ( zeroOnCreate && Core::Formats::HasData( m_Specification.Data ) )
            return Common::MakeFormattedError<bool>(
                 "Image2D '{}' supplies pixel data AND asks for a zero initial content; the data is the content.",
                 m_Specification.Tag );
        if ( zeroOnCreate && m_Specification.Samples > 1 )
            return Common::MakeFormattedError<bool>(
                 "Image2D '{}' is multisampled ({} samples) and asks for a zero initial content; a multisampled "
                 "image carries no transfer usage and is only ever read through its resolve.",
                 m_Specification.Tag, m_Specification.Samples );

        // The complete mip chain for these dimensions is floor(log2(max(w,h)))+1 levels.
        uint32_t maxChainDim = std::max( m_Specification.Width, m_Specification.Height );
        uint32_t maxMipLevels = 1;
        while ( maxChainDim > 1 ) { maxChainDim >>= 1; ++maxMipLevels; }

        // A CHAIN SUPPLIED BY THE CALLER IS THE CHAIN. `MipLevels` is the authority when it is
        // non-empty, and `Mips` is then not consulted — see Image2DSpecification. Setting both is
        // refused rather than resolved: a count and a table that disagree can only be a mistake, and
        // the wrong half of it draws.
        const bool suppliedChain = !m_Specification.MipLevels.empty();
        if ( suppliedChain )
        {
            if ( m_Specification.Mips != 1 )
            {
                return Common::MakeFormattedError<bool>(
                     "Image2D '{}' supplies a {}-level mip chain AND asks for Mips={}. The table is the "
                     "chain; Mips must be left at its default when one is supplied.",
                     m_Specification.Tag, m_Specification.MipLevels.size(), m_Specification.Mips );
            }
            if ( !Core::Formats::HasData( m_Specification.Data ) )
            {
                return Common::MakeFormattedError<bool>(
                     "Image2D '{}' supplies a {}-level mip table and no pixel data for it to describe.",
                     m_Specification.Tag, m_Specification.MipLevels.size() );
            }
            m_Resource.MipLevels = static_cast<uint32_t>( m_Specification.MipLevels.size() );
        }

        // Clamp to the chain length regardless of source. An over-specified Mips count (e.g. a small render
        // target asking for more levels than its size allows) is an invalid vkCreateImage
        // (VUID-VkImageCreateInfo-mipLevels-00958) and produces a broken image -> garbage / GPU faults on
        // some drivers. Clamp defensively so the image is always valid.
        if ( m_Resource.MipLevels > maxMipLevels )
            m_Resource.MipLevels = maxMipLevels;
        if ( m_Resource.MipLevels < 1 )
            m_Resource.MipLevels = 1;

        VkImageLayout finalDefaultLayout = Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );

        VkImageCreateInfo info = { .sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .imageType   = VK_IMAGE_TYPE_2D,
                                   .format      = m_Resource.Format,
                                   .extent      = { m_Specification.Width, m_Specification.Height, 1 },
                                   .mipLevels   = m_Resource.MipLevels,
                                   .arrayLayers = m_Resource.LayerCount,
                                   // 2/4/8 map 1:1 onto the VK_SAMPLE_COUNT_*_BIT values.
                                   .samples = static_cast<VkSampleCountFlagBits>(
                                        m_Specification.Samples > 1 ? m_Specification.Samples : 1 ),
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage  = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                            VK_IMAGE_USAGE_SAMPLED_BIT,
                                   .sharingMode   = VK_SHARING_MODE_EXCLUSIVE,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        // An sRGB image is also viewed through its UNORM alias (GetEncodedView): the two formats are one
        // compatibility class, which the mutable-format bit lets two views of one image use.
        const bool srgb = m_Specification.ColorSpace == Core::Formats::TextureColorSpace::SRGB;
        if ( srgb )
            info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

        // A multisampled image is written by the render pass and consumed by its RESOLVE — plain
        // transfer usage does not apply to it (and mip generation is illegal on MS images).
        if ( m_Specification.Samples > 1 )
            info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

        // A BLOCK FORMAT IS SAMPLED AND TRANSFERRED, AND NOTHING ELSE. `vkGetPhysicalDeviceFormatProperties`
        // reports `sampledImage` and `transferSrc/Dst` for BC7 and BC6H and reports neither
        // `storageImage` nor `colorAttachment` — a shader cannot write a compressed block, and neither
        // can a render pass. Multisampling is out for the same reason a mip blit is (`blitDst = 0`): the
        // resolve would have to write one.
        //
        // NAMED HERE RATHER THAN LEFT TO THE DRIVER, because the driver's answer is the problem: on this
        // machine a BC image is created and used with no validation message even when the feature that
        // makes it legal is switched off (measured — see the TextureCompressionBC suite), so an illegal
        // usage bit is exactly the kind of mistake that works here and fails on the target.
        if ( Core::Formats::IsBlockCompressed( m_Specification.Format ) &&
             ( m_Specification.Usage == Core::Formats::Image2DUsage::Attachment ||
               ( m_Specification.Properties & Core::Formats::Storage ) != 0 || m_Specification.Samples > 1 ) )
        {
            return Common::MakeFormattedError<bool>(
                 "Image2D '{}' asks for format {} as an attachment, a storage image or a {}x multisampled "
                 "image. A block-compressed format can only be sampled and transferred.",
                 m_Specification.Tag, static_cast<uint32_t>( m_Specification.Format ), m_Specification.Samples );
        }

        if ( m_Specification.Usage == Core::Formats::Image2DUsage::Attachment )
            info.usage |= Graphic::Utils::IsDepthFormat( m_Specification.Format ) ?
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        
        if ( m_Specification.Properties & Core::Formats::Storage ) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;

        auto allocResult = allocator->RT_AllocateImage( m_Specification.Tag, info, VMA_MEMORY_USAGE_GPU_ONLY, m_Resource.Image );
        if ( !allocResult.IsSuccess() ) return Common::MakeError<bool>( allocResult.GetError() );
        m_Resource.Allocation = allocResult.GetValue();

        // ITS COST ON THE DEVICE, RECORDED WHERE THE ALLOCATION HAPPENS.
        //
        // THIS USED TO LIVE IN `Image2D::Create`, AND TWO FILES WENT AROUND IT. `VulkanFramebuffer.cpp`
        // builds its colour/depth attachments and its MSAA resolves with `std::make_shared<VulkanImage2D>`
        // directly (2 sites), and `VulkanFallbackTextures.cpp` does the same for 2D, cube and volume
        // fallbacks (5 sites) — seven images in all took a ledger row from the `Image` base constructor
        // and then never reported a size. The images that
        // skipped it are the BIGGEST ones the engine owns: the log's own line says "4 cascade(s) at
        // 2048x2048 ... = 320.0 MiB of attachments", and every one of those bytes was invisible to the
        // only memory figure the engine prints. That is why the ledger total was a floor over 36 of 602
        // rows on the world scene, and why `Image.hpp` claimed that every attachment goes through
        // `Image2D::Create` — a comment, not the code.
        //
        // Here it cannot be skipped: an image that did not run this line did not allocate. And the figure
        // is the allocator's, not a width x height x bytes-per-pixel product computed elsewhere — which
        // additionally is the number that stops existing the day a format is block-compressed.
        RecordDeviceBytes( VulkanAllocator::AllocationSize( m_Resource.Allocation ) );
        NameLedgerRow( m_Specification.Tag );

        // The Tag already named the VMA allocation, which only shows up in a VMA dump. Name the VkImage
        // itself as well so a graphics debugger lists "GBuffer_attachment0" instead of "Image 1234" —
        // without this, finding a specific target in a capture means guessing by size and format.
        if ( !m_Specification.Tag.empty() )
            VKUtils::SetDebugUtilsObjectName( vkDevice, VK_OBJECT_TYPE_IMAGE, m_Specification.Tag,
                                              m_Resource.Image );

        VkImageAspectFlags aspect = Graphic::Utils::IsDepthFormat( m_Specification.Format ) ?
            VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;

        m_Resource.ImageView = Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format, aspect, viewType,
                                                  m_Resource.LayerCount, m_Resource.MipLevels );
        if ( srgb )
            m_EncodedView =
                 Utils::CreateView( vkDevice, m_Resource.Image, GetImageVulkanFormat( m_Specification.Format ),
                                    aspect, viewType, m_Resource.LayerCount, m_Resource.MipLevels );

        if ( m_Specification.Properties & Core::Formats::Sample )
            m_Resource.Sampler = Utils::AcquireSampler( Utils::FilterPolicyOf( m_Specification.Properties ) );

        for ( uint32_t i = 0; i < m_Resource.MipLevels; ++i )
            m_MipViews.push_back( Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format, aspect,
                                                     viewType, m_Resource.LayerCount, 1, i ) );

        if ( m_Specification.Upload == Core::Formats::ImageUpload::Recorded )
        {
            // RECORDED, NOT SUBMITTED (CPU-STREAM-UPLOAD-RING; UE FTexture2DStreamIn's async reallocation): no
            // command buffer is taken here, so a cook worker makes the image and its views; the levels go into the
            // upload ring and RecordUploadStep records their copies on the frame's thread. Until its last step the
            // image is in UNDEFINED, has no bindless slot, and nothing holds it but its uploader.
            const bool plain = m_Specification.Usage == Core::Formats::Image2DUsage::Image2D &&
                               ( m_Specification.Properties & Core::Formats::Storage ) == 0 &&
                               m_Specification.Samples <= 1 && !isArray && !zeroOnCreate &&
                               ( suppliedChain || m_Resource.MipLevels == 1 );
            if ( !plain || !Core::Formats::HasData( m_Specification.Data ) )
                return Common::MakeFormattedError<bool>(
                     "Image2D '{}': a recorded upload is a plain sampled 2D image with pixel data and its whole "
                     "mip table (no attachment, storage, array, multisampling, zero content or generated mips)",
                     m_Specification.Tag );
            const uint64_t size =
                 suppliedChain ? Core::Formats::GetPixelDataSize( m_Specification.Data )
                               : Core::Formats::CalculateImageSize( m_Specification.Width, m_Specification.Height,
                                                                    m_Specification.Format );
            if ( auto staged = StageRecordedUpload( size ); !staged.IsSuccess() )
                return staged;
            m_IsLoaded           = true;
            m_ResourceGeneration = NextResourceGeneration();
            return BOOLSUCCESS;
        }

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "VulkanImage2D::CreateResource: no command buffer: {}",
                                                     cmdAlloc.GetError() );
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        if ( Core::Formats::HasData( m_Specification.Data ) )
        {
            // THE WHOLE CHAIN IS ONE STAGING BUFFER AND ONE `memcpy`, then one copy region per level.
            // The alternative — a buffer per level — is what makes a ten-level 2048x2048 texture ten
            // allocations and ten map/unmap pairs on the frame that first touches it.
            uint64_t size =
                 suppliedChain ? Core::Formats::GetPixelDataSize( m_Specification.Data )
                               : Core::Formats::CalculateImageSize( m_Specification.Width, m_Specification.Height,
                                                                    m_Specification.Format );
            VkBuffer staging; VmaAllocation stagingAlloc;
            VkBufferCreateInfo bInfo = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
            const auto stagingResult =
                 allocator->RT_AllocateBuffer( "Staging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
            if ( !stagingResult.IsSuccess() )
            {
                (void)SubmitWithoutWait( cmd );
                return Common::MakeFormattedError<bool>( "Image2D '{}': {} byte staging buffer failed: {}",
                                                         m_Specification.Tag, size, stagingResult.GetError() );
            }
            stagingAlloc = stagingResult.GetValue();

            {
                MappedMemory staged = allocator->MapMemory( stagingAlloc );
                const auto   wrote =
                     staged.Write( Utils::GetPixelDataPtr( m_Specification.Data ), static_cast<size_t>( size ) );
                if ( !wrote.IsSuccess() )
                {
                    allocator->RT_DestroyBuffer( staging, stagingAlloc );
                    (void)SubmitWithoutWait( cmd );
                    return Common::MakeFormattedError<bool>( "Image2D '{}': {}", m_Specification.Tag,
                                                             wrote.GetError() );
                }
            }

            // Transition UNDEFINED -> TRANSFER_DST_OPTIMAL -> finalDefaultLayout
            TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );

            if ( suppliedChain )
            {
                // One region per level, all out of the one buffer. `bufferOffset` is legal without
                // padding because every level's byte size is a whole multiple of the texel size, so a
                // tightly packed chain lands every level on a texel-size boundary — the container
                // writes it that way for exactly this reason (TextureBinary.hpp).
                std::vector<VkBufferImageCopy> regions;
                regions.reserve( m_Resource.MipLevels );
                uint32_t levelW = m_Specification.Width, levelH = m_Specification.Height;
                for ( uint32_t level = 0; level < m_Resource.MipLevels; ++level )
                {
                    regions.push_back(
                         VkBufferImageCopy{ .bufferOffset     = m_Specification.MipLevels[level].ByteOffset,
                                            .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                  .mipLevel   = level,
                                                                  .layerCount = 1 },
                                            .imageExtent      = { levelW, levelH, 1 } } );
                    levelW = levelW > 1 ? levelW / 2 : 1;
                    levelH = levelH > 1 ? levelH / 2 : 1;
                }
                vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        static_cast<uint32_t>( regions.size() ), regions.data() );
            }
            else
            {
                VkBufferImageCopy copy = {
                     .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                     .imageExtent      = { m_Specification.Width, m_Specification.Height, 1 } };
                vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                        &copy );
            }

            TransitionLayout( cmd, finalDefaultLayout );

            // The bytes are in the staging copy now; the image keeps no second copy of them (ImageFormat.hpp).
            Core::Formats::ReleaseUploadedPixels( m_Specification );
            // SUBMITTED, NOT WAITED FOR (as UE's deferred texture upload): every sampler of this image is on
            // the graphics queue after this submission, so submission order plus the barrier above is the
            // whole dependency. The staging copy is released once the fence is seen signalled.
            const auto submitted = SubmitWithoutWait( cmd, allocator, staging, stagingAlloc );
            if ( !submitted.IsSuccess() )
                return Common::MakeFormattedError<bool>( "Image2D '{}': the upload was not submitted: {}",
                                                         m_Specification.Tag, submitted.GetError() );
        }
        else
        {
            // DESERT_POISON_NEW_MEMORY (VulkanAllocator.hpp): stand in for a driver that does not zero new
            // memory, so a read before the first write shows up as NaN here instead of only on Windows.
            // Multisampled images carry no transfer usage and are only ever read through their resolve.
            // An image that declared a zero initial content (Image2DSpecification::InitialContent) is cleared
            // to zero instead, poison or not: it is read in frames that do not write it, by contract.
            if ( zeroOnCreate )
            {
                TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
                const VkImageSubresourceRange range{ aspect, 0, m_Resource.MipLevels, 0, m_Resource.LayerCount };
                if ( aspect == VK_IMAGE_ASPECT_DEPTH_BIT )
                {
                    const VkClearDepthStencilValue zero{ 0.0f, 0 };
                    vkCmdClearDepthStencilImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                 &zero, 1, &range );
                }
                else
                {
                    const VkClearColorValue zero{};
                    vkCmdClearColorImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
                                          &range );
                }
            }
            else if ( VulkanAllocator::PoisonNewMemory() && ( info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT ) != 0 )
            {
                TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
                const VkImageSubresourceRange range{ aspect, 0, m_Resource.MipLevels, 0, m_Resource.LayerCount };
                if ( aspect == VK_IMAGE_ASPECT_DEPTH_BIT )
                {
                    // Depth must stay in [0, 1]; mid-range is the value least likely to look cleared.
                    const VkClearDepthStencilValue depth{ 0.5f, 0 };
                    vkCmdClearDepthStencilImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                 &depth, 1, &range );
                }
                else
                {
                    VkClearColorValue garbage{};
                    if ( IsIntegerColourFormat( m_Resource.Format ) )
                        std::fill( std::begin( garbage.uint32 ), std::end( garbage.uint32 ), 0xCDCDCDCDu );
                    else
                        std::fill( std::begin( garbage.float32 ), std::end( garbage.float32 ),
                                   std::numeric_limits<float>::quiet_NaN() );
                    vkCmdClearColorImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &garbage, 1,
                                          &range );
                }
            }
            TransitionLayout( cmd, finalDefaultLayout );
            // The clear (or the bare transition) is ordered before every frame that uses the image by the
            // queue and the barrier above; nothing on the CPU waits for it.
            const auto submitted = SubmitWithoutWait( cmd );
            if ( !submitted.IsSuccess() )
                return Common::MakeFormattedError<bool>( "Image2D '{}': the initial clear was not submitted: {}",
                                                         m_Specification.Tag, submitted.GetError() );
        }

        m_IsLoaded           = true;
        m_ResourceGeneration = NextResourceGeneration();

        // A sampled texture gets its bindless slot now, for its GPU life: with uploaded pixels, and without them
        // too (an AM2 texture still cooking is filled later by SetData / RecordSetData into this same view). The
        // pixels are no test of it: ReleaseUploadedPixels above has already emptied Data, and testing it here left
        // every uploaded texture without a slot, drawing the table's missing texture. Attachments, storage and
        // multisampled images never get one (the graph writes them; BindlessTextureTable).
        return RegisterBindless();
    }

    Common::BoolResultStr VulkanImage2D::RegisterBindless()
    {
        // A sampled image, or a colour attachment whose writer declares its bindless readers to the graph
        // (Core::Formats::GraphDeclaredBindless; the table checks the rest).
        const bool graphDeclared = m_Specification.Usage == Core::Formats::Image2DUsage::Attachment &&
                                   ( m_Specification.Properties & Core::Formats::GraphDeclaredBindless ) != 0;
        if ( ( m_Specification.Usage != Core::Formats::Image2DUsage::Image2D && !graphDeclared ) ||
             ( m_Specification.Properties & Core::Formats::Storage ) != 0 || m_Specification.Samples > 1 )
            return BOOLSUCCESS;
        const auto slot = GetBindlessTextureTable().Register( *this );
        if ( !slot.IsSuccess() )
            return Common::MakeFormattedError<bool>( "image '{}': {}", m_Specification.Tag, slot.GetError() );
        m_BindlessSlot = slot.GetValue();
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::StageRecordedUpload( const uint64_t size )
    {
        PendingUpload pending;
        if ( m_Specification.MipLevels.empty() )
            pending.Levels.push_back( Core::Formats::MipLevelSpan{ 0, size } );
        else
            pending.Levels = m_Specification.MipLevels;

        // EVERY SPAN INSIDE THE SOURCE, checked once here, before a byte is copied: both paths read the pixels at
        // the spans' offsets (the staged one through the slice, the full one straight from the blob), and a span
        // past the blob is refused by name rather than read.
        const std::size_t sourceBytes = Core::Formats::GetPixelDataSize( m_Specification.Data );
        if ( Utils::GetPixelDataPtr( m_Specification.Data ) == nullptr || sourceBytes < size )
            return Common::MakeFormattedError<bool>(
                 "Image2D '{}': a recorded upload of {} bytes has {} bytes of owned pixels to read from",
                 m_Specification.Tag, size, sourceBytes );
        for ( std::size_t level = 0; level < pending.Levels.size(); ++level )
        {
            const Core::Formats::MipLevelSpan& span = pending.Levels[level];
            if ( span.ByteOffset > size || span.ByteSize > size - span.ByteOffset )
                return Common::MakeFormattedError<bool>(
                     "Image2D '{}': level {} spans [{}, +{}) past the {} bytes of its chain", m_Specification.Tag,
                     level, span.ByteOffset, span.ByteSize, size );
        }

        auto reservation = VulkanUploadRing::Get().Reserve( size );
        if ( auto* const slice = std::get_if<VulkanUploadRing::Slice>( &reservation ) )
        {
            // THE ONE COPY OF THE BYTES, on the thread that made the image (the cook worker): straight into the
            // ring's mapped system memory, which the copy engine reads; the image keeps no second copy.
            std::memcpy( slice->Mapped, Utils::GetPixelDataPtr( m_Specification.Data ),
                         static_cast<std::size_t>( size ) );
            pending.Lease       = std::move( slice->Lease );
            pending.Buffer      = slice->Buffer;
            pending.SliceOffset = slice->Offset;
            pending.StagedBytes = size;
            Core::Formats::ReleaseUploadedPixels( m_Specification );
        }
        else
        {
            // THE FULL PATH: the live slices are at their ceiling now (or the chain is larger than the ceiling).
            // The pixels stay with the image, in CPU memory, and every RecordUploadStep stages only the levels it
            // records, into a slice of their size: a texture larger than the ceiling goes by levels over several
            // frames, and a full ceiling costs a frame's wait, never a stall.
            pending.Pixels       = std::move( m_Specification.Data );
            m_Specification.Data = Core::Formats::ImagePixelData{};
        }
        m_PendingUpload = std::move( pending );
        return BOOLSUCCESS;
    }

    Common::ResultStr<Image2D::RecordedUploadStep> VulkanImage2D::RecordUploadStep( GpuBatch&      batch,
                                                                                  const uint64_t budgetBytes )
    {
        if ( !m_PendingUpload || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<RecordedUploadStep>( "image '{}': no recorded upload is owed",
                                                                   m_Specification.Tag );
        PendingUpload& pending    = *m_PendingUpload;
        const auto     levelCount = static_cast<uint32_t>( pending.Levels.size() );

        // The levels of this step: from NextLevel while they fit the budget, and one at least.
        const uint32_t first = pending.NextLevel;
        uint32_t       end   = first;
        uint64_t       bytes = 0;
        while ( end < levelCount && ( end == first || bytes + pending.Levels[end].ByteSize <= budgetBytes ) )
            bytes += pending.Levels[end++].ByteSize;

        VkBuffer                    source = pending.Buffer;
        std::shared_ptr<const void> lease  = pending.Lease;
        std::vector<uint64_t>       offsets;
        offsets.reserve( end - first );
        if ( pending.Buffer != VK_NULL_HANDLE )
        {
            // STAGED: the chain is in the slice already. Asked by the buffer, not by `if ( lease )`.
            for ( uint32_t level = first; level < end; ++level )
            {
                const Core::Formats::MipLevelSpan& span = pending.Levels[level];
                if ( span.ByteOffset > pending.StagedBytes ||
                     span.ByteSize > pending.StagedBytes - span.ByteOffset )
                    return Common::MakeFormattedError<RecordedUploadStep>(
                         "image '{}': level {} [{}, +{}) lies outside its {}-byte staged slice",
                         m_Specification.Tag, level, span.ByteOffset, span.ByteSize, pending.StagedBytes );
                offsets.push_back( pending.SliceOffset + span.ByteOffset );
            }
        }
        else
        {
            // THE PIXELS ARE OWNED HERE OR THE STEP IS REFUSED: a pending upload whose source is gone is an error
            // value, never a read of null + offset.
            const auto* const pixels = static_cast<const std::byte*>( Utils::GetPixelDataPtr( pending.Pixels ) );
            const std::size_t sourceBytes = Core::Formats::GetPixelDataSize( pending.Pixels );
            if ( pixels == nullptr )
                return Common::MakeFormattedError<RecordedUploadStep>(
                     "image '{}': level {} is neither staged nor held: the upload owns no pixels to copy",
                     m_Specification.Tag, first );
            for ( uint32_t level = first; level < end; ++level )
            {
                const Core::Formats::MipLevelSpan& span = pending.Levels[level];
                if ( span.ByteOffset > sourceBytes || span.ByteSize > sourceBytes - span.ByteOffset )
                    return Common::MakeFormattedError<RecordedUploadStep>(
                         "image '{}': level {} [{}, +{}) lies outside its {} bytes of pixels", m_Specification.Tag,
                         level, span.ByteOffset, span.ByteSize, sourceBytes );
            }
            auto        reservation = VulkanUploadRing::Get().Reserve( bytes );
            auto* const slice       = std::get_if<VulkanUploadRing::Slice>( &reservation );
            if ( slice == nullptr )
            {
                // get_if, not get: std::get throws bad_variant_access, and nothing here may throw.
                const auto* const full = std::get_if<VulkanUploadRing::Full>( &reservation );
                if ( full == nullptr || full->NeverFits )
                    return Common::MakeFormattedError<RecordedUploadStep>(
                         "image '{}': level {} ({} bytes) cannot be staged: it is larger than the {} MB ceiling "
                         "of the upload slices, or its slice could not be made",
                         m_Specification.Tag, first, bytes, VulkanUploadRing::kCapacity / ( 1024ull * 1024ull ) );
                return Common::MakeSuccess( RecordedUploadStep{ 0, false } ); // full now: the next frame retries
            }
            uint64_t written = 0;
            for ( uint32_t level = first; level < end; ++level )
            {
                const Core::Formats::MipLevelSpan& span = pending.Levels[level];
                if ( span.ByteSize > slice->Size - written )
                    return Common::MakeFormattedError<RecordedUploadStep>(
                         "image '{}': level {} ({} bytes) does not fit the {}-byte slice reserved for it",
                         m_Specification.Tag, level, span.ByteSize, slice->Size );
                std::memcpy( slice->Mapped + written, pixels + span.ByteOffset,
                             static_cast<std::size_t>( span.ByteSize ) );
                offsets.push_back( slice->Offset + written );
                written += span.ByteSize;
            }
            source = slice->Buffer;
            lease  = slice->Lease;
        }

        std::vector<VkBufferImageCopy> regions;
        regions.reserve( end - first );
        for ( uint32_t level = first; level < end; ++level )
        {
            const VkExtent3D extent{ std::max( 1u, m_Specification.Width >> level ),
                                     std::max( 1u, m_Specification.Height >> level ), 1 };
            regions.push_back( VkBufferImageCopy{
                 .bufferOffset     = offsets[level - first],
                 .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                       .mipLevel   = level,
                                       .layerCount = 1 },
                 .imageExtent      = extent } );
        }

        const VkCommandBuffer cmd = RecordingBuffer( batch );
        if ( !pending.Begun )
        {
            TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
            pending.Begun = true;
        }
        vkCmdCopyBufferToImage( cmd, source, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                static_cast<uint32_t>( regions.size() ), regions.data() );
        // The slice outlives the copy: the batch drops its lease once its submission's upload-timeline value is
        // reached (GpuBatch::IsComplete), which is when the ring may hand those bytes out again.
        batch.Retain( std::move( lease ) );
        pending.NextLevel = end;
        if ( end < levelCount )
            return Common::MakeSuccess( RecordedUploadStep{ bytes, false } );

        // THE LAST LEVEL: sampled from here on. The barrier's first scope is every earlier submission on the
        // queue,
        // so the levels an earlier frame's batch copied are covered too.
        TransitionLayout( cmd, Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties ) );
        m_PendingUpload.reset();
        if ( auto registered = RegisterBindless(); !registered.IsSuccess() )
            return Common::MakeError<RecordedUploadStep>( registered.GetError() );
        return Common::MakeSuccess( RecordedUploadStep{ bytes, true } );
    }

    namespace
    {
        // Single-mip layout barrier with explicit stage/access masks (the blit chain needs precise
        // per-mip synchronization, which the whole-image TransitionLayout can't express).
        void MipBarrier( VkCommandBuffer cmd, VkImage image, uint32_t mip, VkImageLayout oldLayout,
                         VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                         VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage )
        {
            VkImageMemoryBarrier b = {
                 .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                 .srcAccessMask       = srcAccess,
                 .dstAccessMask       = dstAccess,
                 .oldLayout           = oldLayout,
                 .newLayout           = newLayout,
                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                 .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                 .image               = image,
                 .subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1 } };
            vkCmdPipelineBarrier( cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b );
        }
    } // namespace

    void VulkanImage2D::GenerateMips( VkCommandBuffer cmd, VkImageLayout finalLayout )
    {
        // The whole image arrives in TRANSFER_DST_OPTIMAL with mip 0 populated. Walk down the chain:
        // transition the source mip to TRANSFER_SRC, blit (linear) into the next mip, then park the
        // source mip in finalLayout. The last mip is transitioned at the end.
        int32_t mipW = static_cast<int32_t>( m_Specification.Width );
        int32_t mipH = static_cast<int32_t>( m_Specification.Height );

        for ( uint32_t i = 1; i < m_Resource.MipLevels; ++i )
        {
            MipBarrier( cmd, m_Resource.Image, i - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );

            const int32_t nextW = mipW > 1 ? mipW / 2 : 1;
            const int32_t nextH = mipH > 1 ? mipH / 2 : 1;

            VkImageBlit blit = {
                 .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 },
                 .srcOffsets     = { { 0, 0, 0 }, { mipW, mipH, 1 } },
                 .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1 },
                 .dstOffsets     = { { 0, 0, 0 }, { nextW, nextH, 1 } } };
            vkCmdBlitImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_Resource.Image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR );

            // Source mip done -> park it in the final sampled layout.
            MipBarrier( cmd, m_Resource.Image, i - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, finalLayout,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT );

            mipW = nextW;
            mipH = nextH;
        }

        // The last mip never served as a blit source; move it from TRANSFER_DST to the final layout.
        MipBarrier( cmd, m_Resource.Image, m_Resource.MipLevels - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    finalLayout, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT );

        m_Resource.Layout = finalLayout;
    }

    void VulkanImage2D::UploadData( VkCommandBuffer cmd, VkBuffer staging )
    {
        // This is only used for runtime updates, assuming current layout is already SHADER_READ_ONLY_OPTIMAL or similar
        VkImageLayout originalLayout = m_Resource.Layout;
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
        
        VkBufferImageCopy copy = { .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                                   .imageExtent = { m_Specification.Width, m_Specification.Height, 1 } };
        vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy );
        
        TransitionLayout( cmd, originalLayout );
    }

    namespace
    {
        /// One image->buffer copy: a one-off submission of its own, or recorded into a frame's command buffer
        /// (RecordReadbackInFrame), whose completion is that frame's fence. Owns the staging buffer (and the
        /// one-off submission); the destructor hands the buffer to the allocator's frame-retired queue. A copy
        /// without a pixel source is a raw one (an environment cube's levels, a scene colour): ReadBytes only.
        class VulkanImageReadback final : public ImageReadback
        {
        public:
            VulkanImageReadback( VkBuffer staging, VmaAllocation allocation, uint64_t bytes, std::size_t pixels,
                                 std::optional<Graphic::PackedPixelSource> source,
                                 CommandBufferAllocator::Submitted         submitted )
                 : m_Staging( staging ), m_Allocation( allocation ), m_Bytes( bytes ), m_Pixels( pixels ),
                   m_Source( source ), m_Submitted( submitted )
            {
            }
            // A copy recorded into FRAME @p frame's command buffer in slot @p slot (RecordReadbackInFrame): no
            // submission of its own. The frame's submit carries it, and the frame's own fence says it ran
            // (UE FRHIGPUTextureReadback::IsReady): no event, nothing else to signal.
            struct InFrame
            {
                uint32_t Slot  = 0;
                uint64_t Frame = 0;
            };
            VulkanImageReadback( VkBuffer staging, VmaAllocation allocation, uint64_t bytes, std::size_t pixels,
                                 std::optional<Graphic::PackedPixelSource> source, InFrame frame )
                 : m_Staging( staging ), m_Allocation( allocation ), m_Bytes( bytes ), m_Pixels( pixels ),
                   m_Source( source ), m_Frame( frame )
            {
            }

            VulkanImageReadback( const VulkanImageReadback& )            = delete;
            VulkanImageReadback& operator=( const VulkanImageReadback& ) = delete;
            VulkanImageReadback( VulkanImageReadback&& )                 = delete;
            VulkanImageReadback& operator=( VulkanImageReadback&& )      = delete;

            ~VulkanImageReadback() override
            {
                if ( !m_Frame )
                    CommandBufferAllocator::GetInstance().RT_ReleaseSubmitted( m_Submitted );
                // THE FRAME-RETIRED QUEUE, NOT A WAIT (VulkanAllocator::IsRetired). The buffer is queued under the
                // destroying thread's frame, never older than the frame that recorded the copy (a thread only
                // records or counts frames at or after it), so it is destroyed only after that frame's slot fence
                // was waited: a frame copy still queued or executing keeps its buffer, and nothing here blocks.
                Allocator()->RT_DestroyBuffer( m_Staging, m_Allocation );
            }

            [[nodiscard]] bool IsComplete() const override
            {
                if ( m_Frame )
                    return VulkanFrameLoop::IsFrameDone( m_Frame->Slot, m_Frame->Frame );
                return CommandBufferAllocator::GetInstance().IsComplete( m_Submitted );
            }

            // Blocks until the copy completed. A one-off copy: on the submit thread a copy still queued behind
            // the entry it runs is submitted first, so this is never a wait on itself (WaitComplete). A frame
            // copy: that frame's slot fence and nothing wider; refused when the frame was never handed over.
            [[nodiscard]] Common::BoolResultStr Wait() const override
            {
                if ( m_Frame )
                    return VulkanFrameLoop::WaitFrameDone( m_Frame->Slot, m_Frame->Frame );
                return CommandBufferAllocator::GetInstance().WaitComplete( m_Submitted );
            }

            [[nodiscard]] Common::ResultStr<std::vector<uint8_t>> ReadRGBA8() const override
            {
                if ( !m_Source )
                    return Common::MakeError<std::vector<uint8_t>>(
                         "ReadRGBA8: this readback is a raw copy with no RGBA8 packing; use ReadBytes()" );
                auto raw = ReadBytes();
                if ( !raw.IsSuccess() )
                    return raw;
                return Common::MakeSuccess(
                     Graphic::PackToRGBA8( raw.GetValue().data(), raw.GetValue().size(), m_Pixels, *m_Source ) );
            }

            [[nodiscard]] Common::ResultStr<std::vector<uint8_t>> ReadBytes() const override
            {
                if ( !IsComplete() )
                    return Common::MakeError<std::vector<uint8_t>>(
                         "ReadBytes: the GPU copy has not completed yet; poll IsComplete() first" );
                // Reached but refused (CommandBufferAllocator::IsRefused): the copy never ran, so the staging
                // buffer holds no pixels of the image; the refusal is the answer, not its uninitialised bytes.
                // A frame's copy has no submission of its own: its frame's fence signals only once the copy ran.
                if ( !m_Frame && CommandBufferAllocator::GetInstance().IsRefused( m_Submitted ) )
                    return Common::MakeError<std::vector<uint8_t>>(
                         "ReadBytes: the copy's submission was refused by the driver (see the log); nothing was "
                         "copied" );
                std::vector<uint8_t> raw( static_cast<std::size_t>( m_Bytes ) );
                MappedMemory         mapped = Allocator()->MapMemory( m_Allocation );
                const auto           read   = mapped.ReadInto( raw.data(), raw.size() );
                if ( !read.IsSuccess() )
                    return Common::MakeFormattedError<std::vector<uint8_t>>( "ReadBytes: {}", read.GetError() );
                mapped.Unmap();
                return Common::MakeSuccess( std::move( raw ) );
            }

        private:
            static VulkanAllocator* Allocator()
            {
                return SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                     ->GetVulkanAllocator()
                     .get();
            }

            VkBuffer                                  m_Staging;
            VmaAllocation                             m_Allocation;
            uint64_t                                  m_Bytes;
            std::size_t                               m_Pixels;
            std::optional<Graphic::PackedPixelSource> m_Source;
            CommandBufferAllocator::Submitted         m_Submitted{}; // one-off copy only
            std::optional<InFrame>                    m_Frame;       // frame copy only
        };
    } // namespace

    Common::ResultStr<std::vector<uint8_t>> VulkanImage2D::ReadPixelsRGBA8()
    {
        // The blocking form is the split one plus a wait: one copy path, so the two cannot drift apart.
        auto begun = BeginReadbackRGBA8();
        if ( !begun.IsSuccess() )
            return Common::MakeError<std::vector<uint8_t>>( begun.GetError() );
        const std::shared_ptr<ImageReadback>& readback = begun.GetValue();
        // A WAIT, NOT A SPIN ON IsComplete (REVIEW G1): on the submit thread a spin would never see a copy still
        // queued behind the entry it runs; Wait submits it there first. A lost device ends the wait.
        if ( const auto waited = readback->Wait(); !waited )
            return Common::MakeFormattedError<std::vector<uint8_t>>( "ReadPixelsRGBA8: {}", waited.GetError() );
        return readback->ReadRGBA8();
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>>
    VulkanImage2D::BeginCopyToHost( std::optional<Graphic::PackedPixelSource> source, std::string_view caller )
    {
        using Result     = std::shared_ptr<ImageReadback>;
        const uint32_t w = m_Specification.Width;
        const uint32_t h = m_Specification.Height;
        const auto     fmt = m_Specification.Format;
        if ( const auto refused = CopyToHostRefusal( caller ); !refused.IsSuccess() )
            return Common::MakeError<Result>( refused.GetError() );

        auto allocator =
             SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();

        const uint64_t     srcSize = Core::Formats::CalculateImageSize( w, h, fmt ); // GPU bytes
        VkBuffer           staging = VK_NULL_HANDLE;
        VkBufferCreateInfo bInfo   = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size  = srcSize,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        auto allocRes = allocator->RT_AllocateBuffer( "ThumbReadback", bInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, staging );
        if ( !allocRes.IsSuccess() )
            return Common::MakeFormattedError<Result>( "{}: {} byte readback buffer failed: {}", caller, srcSize,
                                                       allocRes.GetError() );
        VmaAllocation stagingAlloc = allocRes.GetValue();

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<Result>( "{}: no command buffer: {}", caller, cmdAlloc.GetError() );
        }
        const VkCommandBuffer cmd = cmdAlloc.GetValue();
        RecordCopyToHost( cmd, staging );
        auto submitted = CommandBufferAllocator::GetInstance().RT_SubmitCommandBufferGraphic( cmd );
        if ( !submitted.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<Result>( "{}: {}", caller, submitted.GetError() );
        }
        return Common::MakeSuccess<Result>( std::make_shared<VulkanImageReadback>(
             staging, stagingAlloc, srcSize, static_cast<std::size_t>( w ) * h, source, submitted.GetValue() ) );
    }

    void VulkanImage2D::RecordCopyToHost( VkCommandBuffer cmd, VkBuffer staging )
    {
        const uint32_t      w        = m_Specification.Width;
        const uint32_t      h        = m_Specification.Height;
        const VkImageLayout original = m_Resource.Layout;
        // EXPLICIT, WHOLE-QUEUE DEPENDENCIES instead of a device idle. The copy is submitted behind every
        // frame already on the graphics queue, so waiting on all their writes here is what the callers'
        // WaitDeviceIdle used to buy; the release barrier orders the next frame's render into this image
        // after the copy's read.
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT );
        VkBufferImageCopy copy = { .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
                                   .imageExtent      = { w, h, 1 } };
        vkCmdCopyImageToBuffer( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy );
        // The fence alone does not make the copy's writes visible to a host read: without this the worker
        // may map the staging buffer and read bytes the transfer has not yet made available to the host.
        const VkBufferMemoryBarrier toHost = { .sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                               .pNext               = nullptr,
                                               .srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT,
                                               .dstAccessMask       = VK_ACCESS_HOST_READ_BIT,
                                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                               .buffer              = staging,
                                               .offset              = 0,
                                               .size                = VK_WHOLE_SIZE };
        vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                              &toHost, 0, nullptr );
        TransitionLayout(
             cmd, original == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : original,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
             VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT );
    }

    Common::BoolResultStr VulkanImage2D::CopyToHostRefusal( std::string_view caller ) const
    {
        const uint32_t w = m_Specification.Width;
        const uint32_t h = m_Specification.Height;
        if ( w == 0 || h == 0 || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<bool>( "{}: the image is {}x{} and its VkImage is {}", caller, w, h,
                                                     m_Resource.Image == VK_NULL_HANDLE ? "null" : "valid" );
        if ( m_Specification.ArrayLayers > 0 )
            return Common::MakeFormattedError<bool>(
                 "{}: '{}' is a {}-layer array; the readback reads one 2D image", caller, m_Specification.Tag,
                 m_Specification.ArrayLayers );
        return BOOLSUCCESS;
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>> VulkanImage2D::RecordReadbackInFrame()
    {
        const auto source = RGBA8SourceOf( m_Specification.Format );
        if ( !source )
            return Common::MakeFormattedError<std::shared_ptr<ImageReadback>>(
                 "RecordReadbackInFrame: image format {} has no RGBA8 packing",
                 static_cast<int>( m_Specification.Format ) );
        return RecordCopyInFrame( source, "RecordReadbackInFrame" );
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>> VulkanImage2D::RecordBytesReadbackInFrame()
    {
        return RecordCopyInFrame( std::nullopt, "RecordBytesReadbackInFrame" );
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>>
    VulkanImage2D::RecordCopyInFrame( std::optional<Graphic::PackedPixelSource> source, std::string_view caller )
    {
        using Result = std::shared_ptr<ImageReadback>;
        if ( const auto refused = CopyToHostRefusal( caller ); !refused.IsSuccess() )
            return Common::MakeError<Result>( refused.GetError() );

        // THE FRAME'S CURRENT COMMAND BUFFER (its tail, outside any graph): what is recorded here is submitted by
        // this frame's PresentFinalImage, after the frame's views and interface, before any later frame's work.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast) - this file is the Vulkan backend.
        const VkCommandBuffer cmd = static_cast<VulkanRendererAPI&>( *Renderer::GetInstance().GetRendererAPI() )
                                         .GetCurrentCommandBuffer();
        if ( cmd == VK_NULL_HANDLE )
            return Common::MakeFormattedError<Result>(
                 "{}: the frame has no open command buffer (its begin failed, or a graph could not re-arm one; "
                 "see the [Renderer] line above); nothing to record the copy into",
                 caller );
        // The frame this copy rides on, as the frame loop's hand-off will name it (the recording slot and number
        // bound to this job; the game thread's inline): its fence is the copy's completion.
        const auto&                        frames = Engine::FrameManager::GetInstance();
        const VulkanImageReadback::InFrame inFrame{ .Slot  = frames.GetCurrentFrameIndex(),
                                                    .Frame = frames.GetAbsoluteFrameCount() };

        auto allocator =
             SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();
        const uint64_t     bytes   = Core::Formats::CalculateImageSize( m_Specification.Width, m_Specification.Height,
                                                                        m_Specification.Format );
        VkBuffer           staging = VK_NULL_HANDLE;
        VkBufferCreateInfo bInfo   = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size  = bytes,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        auto allocRes = allocator->RT_AllocateBuffer( "FrameReadback", bInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, staging );
        if ( !allocRes.IsSuccess() )
            return Common::MakeFormattedError<Result>( "{}: {} byte readback buffer failed: {}", caller, bytes,
                                                       allocRes.GetError() );

        RecordCopyToHost( cmd, staging );
        return Common::MakeSuccess<Result>( std::make_shared<VulkanImageReadback>(
             staging, allocRes.GetValue(), bytes,
             static_cast<std::size_t>( m_Specification.Width ) * m_Specification.Height, source, inFrame ) );
    }

    std::optional<Graphic::PackedPixelSource> VulkanImage2D::RGBA8SourceOf( const Core::Formats::ImageFormat fmt )
    {
        switch ( fmt )
        {
            case Core::Formats::ImageFormat::RGBA8F:
                return Graphic::PackedPixelSource::RGBA8;
            case Core::Formats::ImageFormat::BGRA8F:
                return Graphic::PackedPixelSource::BGRA8;
            case Core::Formats::ImageFormat::RGBA32F:
                return Graphic::PackedPixelSource::RGBA32F;
            // The tonemap / FXAA targets (ViewTargetFormats kTonemap, kFXAA; HDR-OUTPUT): display-encoded values,
            // clamped and quantised like RGBA32F — on an HDR output the clamp is the SDR rendition.
            case Core::Formats::ImageFormat::RGBA16F:
                return Graphic::PackedPixelSource::RGBA16F;
            default:
                return std::nullopt; // only colour formats the pack knows
        }
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>> VulkanImage2D::BeginReadbackRGBA8()
    {
        using Result      = std::shared_ptr<ImageReadback>;
        const auto source = RGBA8SourceOf( m_Specification.Format );
        if ( !source )
            return Common::MakeFormattedError<Result>( "BeginReadbackRGBA8: image format {} has no RGBA8 packing",
                                                       static_cast<int>( m_Specification.Format ) );
        return BeginCopyToHost( source, "BeginReadbackRGBA8" );
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>> VulkanImage2D::BeginReadbackBytes()
    {
        return BeginCopyToHost( std::nullopt, "BeginReadbackBytes" );
    }

    void VulkanImage2D::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout, uint32_t mip )
    {
        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, m_Resource.Format,
                                                               m_Resource.Layout, newLayout, m_Resource.LayerCount,
                                                               mip == 0 ? m_Resource.MipLevels : 1 );
        m_Resource.Layout = newLayout;
    }

    void VulkanImage2D::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout,
                                          VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                                          VkAccessFlags srcAccess, VkAccessFlags dstAccess )
    {
        // The aspect comes from the FORMAT. This used to be a hardcoded COLOR bit, which is why the scene
        // depth attachment could not be moved to SHADER_READ_ONLY for a compute read: naming COLOR on a
        // D24S8 image is a VUID-VkImageMemoryBarrier-image-03319 violation, and naming DEPTH alone on a
        // packed depth+stencil image is another.
        VkImageSubresourceRange range{ .aspectMask     = GetImageVulkanAspect( m_Specification.Format ),
                                       .baseMipLevel   = 0,
                                       .levelCount     = m_Resource.MipLevels,
                                       .baseArrayLayer = 0,
                                       .layerCount     = m_Resource.LayerCount };
        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, srcAccess, dstAccess,
                                                               m_Resource.Layout, newLayout, srcStage,
                                                               dstStage, range );
        m_Resource.Layout = newLayout;
    }

    VkImageLayout VulkanImage2D::GetDefaultLayout() const
    {
        return Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );
    }

    VkImageView VulkanImage2D::GetMipView( uint32_t level ) const
    {
        return m_MipViews[level];
    }

    Common::BoolResultStr VulkanImage2D::TakeDeviceImageFrom( Image2D& replacement )
    {
        auto* other = dynamic_cast<VulkanImage2D*>( &replacement );
        if ( other == nullptr || other == this )
            return Common::MakeFormattedError<bool>(
                 "image '{}': TakeDeviceImageFrom needs another Vulkan 2D image", m_Specification.Tag );
        const auto plain = []( const Core::Formats::Image2DSpecification& spec )
        {
            return spec.Usage == Core::Formats::Image2DUsage::Image2D &&
                   ( spec.Properties & Core::Formats::Storage ) == 0 && spec.Samples <= 1 && spec.ArrayLayers == 0;
        };
        if ( !plain( m_Specification ) || !plain( other->m_Specification ) )
            return Common::MakeFormattedError<bool>(
                 "image '{}': TakeDeviceImageFrom swaps plain sampled 2D images only ('{}' or this one is an "
                 "attachment, storage, multisampled or array image)",
                 m_Specification.Tag, other->m_Specification.Tag );
        if ( m_Specification.Format != other->m_Specification.Format )
            return Common::MakeFormattedError<bool>(
                 "image '{}': TakeDeviceImageFrom across formats ({} <- {})", m_Specification.Tag,
                 static_cast<int>( m_Specification.Format ), static_cast<int>( other->m_Specification.Format ) );
        if ( !other->m_IsLoaded || other->m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<bool>(
                 "image '{}': TakeDeviceImageFrom an image with no device image", m_Specification.Tag );

        // The graph's cached handles name each side's own VkImage: both are retired, and remade on next import.
        DropGraphTexture();
        other->DropGraphTexture();
        // The specification is not assignable whole (its tag and usage are the image's identity): the size and the
        // level description are what the streamed read changed.
        std::swap( m_Specification.Width, other->m_Specification.Width );
        std::swap( m_Specification.Height, other->m_Specification.Height );
        std::swap( m_Specification.Mips, other->m_Specification.Mips );
        std::swap( m_Specification.MipLevels, other->m_Specification.MipLevels );
        std::swap( m_Resource, other->m_Resource );
        std::swap( m_MipViews, other->m_MipViews );
        std::swap( m_EncodedView, other->m_EncodedView );
        std::swap( m_IsLoaded, other->m_IsLoaded );
        m_ResourceGeneration        = NextResourceGeneration();
        other->m_ResourceGeneration = NextResourceGeneration();
        RecordDeviceBytes( VulkanAllocator::AllocationSize( m_Resource.Allocation ) );
        other->RecordDeviceBytes( VulkanAllocator::AllocationSize( other->m_Resource.Allocation ) );

        // The bindless slot is this image's for its life (rows and layer tables hold its index): it is pointed at
        // the new view. An image that had none takes the replacement's, which then has nothing to release.
        // GPUSCENE-UAF-MAC: EVERY SLOT NAMES ITS OWN IMAGE'S VIEW. The replacement is a sampled image too, so it
        // was given a slot of its own when it was made (RegisterBindless), naming the view this image has just
        // taken. Left so, two slots named one view and the replacement's kept naming it after the swap: when this
        // image swapped again (the next streamed level) or was released, that view was destroyed past the frames
        // in flight while the replacement's slot - released only when the replacement dies, after its copy's
        // fence - still named it, and the next set the table built (Rebuild writes every live slot: a Rewrite, a
        // Release, growth) or kept binding named a destroyed view. MoltenVK makes the written descriptors of a
        // bound set resident at vkQueueSubmit: SIGSEGV in useResources (WP-DATA-LAYERS, WP-FAR-2, WP22-REST
        // while textures stream). The replacement's slot is pointed at the view it now holds (this image's old
        // one), which its own release destroys together with the slot - the same pairing as every image's.
        if ( m_BindlessSlot.IsValid() )
        {
            GetBindlessTextureTable().Rewrite( m_BindlessSlot, *this );
            if ( other->m_BindlessSlot.IsValid() )
                GetBindlessTextureTable().Rewrite( other->m_BindlessSlot, *other );
        }
        else
            std::swap( m_BindlessSlot, other->m_BindlessSlot );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::StreamOutLevels( const uint32_t droppedLevels )
    {
        const bool plain = m_Specification.Usage == Core::Formats::Image2DUsage::Image2D &&
                           ( m_Specification.Properties & Core::Formats::Storage ) == 0 &&
                           m_Specification.Samples <= 1 && m_Specification.ArrayLayers == 0;
        if ( !plain )
            return Common::MakeFormattedError<bool>(
                 "image '{}': StreamOutLevels streams plain sampled 2D images only (this one is an attachment, "
                 "storage, multisampled or array image)",
                 m_Specification.Tag );
        if ( !m_IsLoaded || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<bool>(
                 "image '{}': StreamOutLevels on an image with no device image", m_Specification.Tag );
        if ( droppedLevels == 0 || droppedLevels >= m_Resource.MipLevels )
            return Common::MakeFormattedError<bool>(
                 "image '{}': StreamOutLevels asked to drop {} of its {} level(s); it must drop at least one and "
                 "keep at least one",
                 m_Specification.Tag, droppedLevels, m_Resource.MipLevels );

        // The kept chain, as a data-less image of the same format and colour space: it is written by the copy
        // below and by nothing else, before any frame samples it (the swap happens after the copy is recorded on
        // the same queue).
        const uint32_t                            kept   = m_Resource.MipLevels - droppedLevels;
        const uint32_t                            width  = std::max( 1u, m_Specification.Width >> droppedLevels );
        const uint32_t                            height = std::max( 1u, m_Specification.Height >> droppedLevels );
        const Core::Formats::Image2DSpecification spec   = { .Tag        = m_Specification.Tag,
                                                             .Width      = width,
                                                             .Height     = height,
                                                             .Format     = m_Specification.Format,
                                                             .Mips       = kept,
                                                             .Usage      = m_Specification.Usage,
                                                             .Properties = m_Specification.Properties,
                                                             .ColorSpace = m_Specification.ColorSpace };
        auto                                      staged = std::make_shared<VulkanImage2D>( spec );
        if ( auto created = staged->RT_Invalidate(); !created.IsSuccess() )
            return Common::MakeFormattedError<bool>( "image '{}': the {}x{} image to stream out into was not "
                                                     "created: {}",
                                                     m_Specification.Tag, width, height, created.GetError() );
        if ( staged->m_Resource.MipLevels != kept )
            return Common::MakeFormattedError<bool>( "image '{}': the {}x{} stream-out image holds {} level(s), "
                                                     "not the {} kept",
                                                     m_Specification.Tag, width, height,
                                                     staged->m_Resource.MipLevels, kept );
        // The ledger row moves with the pixels, as in Texture2D::ReplaceLevels.
        staged->ClaimOwnership( GetResourceOwner(), GetOwningAsset() );

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "image '{}': StreamOutLevels: no command buffer: {}",
                                                     m_Specification.Tag, cmdAlloc.GetError() );
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // First scope ALL_COMMANDS: a frame still sampling this image finishes before its layout moves; the
        // next frame finds both images in their default layout.
        const VkImageLayout original = m_Resource.Layout;
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT );
        staged->TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_READ_BIT,
                                  VK_ACCESS_TRANSFER_WRITE_BIT );
        std::vector<VkImageCopy> regions;
        regions.reserve( kept );
        uint32_t w = width, h = height;
        for ( uint32_t level = 0; level < kept; ++level )
        {
            regions.push_back( VkImageCopy{ .srcSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                .mipLevel       = droppedLevels + level,
                                                                .baseArrayLayer = 0,
                                                                .layerCount     = 1 },
                                            .dstSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                .mipLevel       = level,
                                                                .baseArrayLayer = 0,
                                                                .layerCount     = 1 },
                                            .extent         = { w, h, 1 } } );
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
        vkCmdCopyImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staged->m_Resource.Image,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>( regions.size() ),
                        regions.data() );
        TransitionLayout( cmd, original == VK_IMAGE_LAYOUT_UNDEFINED ? GetDefaultLayout() : original,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT );
        staged->TransitionLayout( cmd, staged->GetDefaultLayout(), VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_MEMORY_READ_BIT );

        // NO WAIT (UE's stream-out is asynchronous too): the frames that sample the new levels are submitted
        // after this on the same queue, and the barriers make the copy visible to them. The staged object holds
        // the OLD device image after the swap below; it is kept until the copy's fence has signalled, and its
        // destructor then releases that image past the frames in flight, as every release is.
        auto swapped = TakeDeviceImageFrom( *staged );
        if ( !swapped.IsSuccess() )
        {
            // Nothing samples `staged`; the recorded copy still runs and is released with it.
            (void)CommandBufferAllocator::GetInstance().RT_SubmitGraphicThenRelease( cmd, [staged] {} );
            return swapped;
        }
        const auto submitted =
             CommandBufferAllocator::GetInstance().RT_SubmitGraphicThenRelease( cmd, [staged] {} );
        if ( !submitted.IsSuccess() )
        {
            // The copy never ran: take the old levels back, they are still whole.
            if ( auto back = TakeDeviceImageFrom( *staged ); !back.IsSuccess() )
                return Common::MakeFormattedError<bool>( "image '{}': the stream-out copy was not submitted ({}) "
                                                         "and the old levels could not be taken "
                                                         "back: {}",
                                                         m_Specification.Tag, submitted.GetError(),
                                                         back.GetError() );
            return Common::MakeFormattedError<bool>( "image '{}': the stream-out copy was not submitted: {}",
                                                     m_Specification.Tag, submitted.GetError() );
        }
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage2D::CopyLayersFrom( std::span<const Image2D* const> sources )
    {
        if ( !m_IsLoaded || m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<bool>( "CopyLayersFrom: the array '{}' is not created",
                                                     m_Specification.Tag );
        if ( m_Specification.ArrayLayers == 0 || sources.size() != m_Specification.ArrayLayers )
            return Common::MakeFormattedError<bool>(
                 "CopyLayersFrom: '{}' has {} array layer(s) and was handed {} source(s); one source per layer",
                 m_Specification.Tag, m_Specification.ArrayLayers, sources.size() );

        // Every source is checked before anything is recorded, so a refusal leaves the array and every source
        // as they were. The error names the layer, the source and the field: this is the only place that has
        // all three. A source may hold MORE levels on top than the array (TEX-STREAMING: its streamed mips came
        // in, its neighbour's did not yet); the array is then filled from the source's level whose size is the
        // array's, as UE streams a texture array whole at one mip level. A source with no level of the array's
        // size, or too few levels below it, is refused.
        std::vector<VulkanImage2D*> vk( sources.size(), nullptr );
        std::vector<uint32_t>       firstLevel( sources.size(), 0 );
        for ( size_t i = 0; i < sources.size(); ++i )
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the copy moves the source's layout and back
            auto* src = dynamic_cast<VulkanImage2D*>( const_cast<Image2D*>( sources[i] ) );
            if ( src == nullptr || src->m_Resource.Image == VK_NULL_HANDLE )
                return Common::MakeFormattedError<bool>( "CopyLayersFrom: layer {} of '{}' has no created image",
                                                         i, m_Specification.Tag );
            const auto& ss  = src->m_Specification;
            uint32_t    off = 0;
            while ( off + 1 < src->m_Resource.MipLevels &&
                    std::max( 1u, ss.Width >> off ) > m_Specification.Width )
                ++off;
            const bool sized = std::max( 1u, ss.Width >> off ) == m_Specification.Width &&
                               std::max( 1u, ss.Height >> off ) == m_Specification.Height;
            const char* field = ss.ArrayLayers != 0                           ? "its being an array itself"
                                : !sized                                      ? "size"
                                : ss.Format != m_Specification.Format         ? "format"
                                : ss.ColorSpace != m_Specification.ColorSpace ? "colour space (sRGB / linear)"
                                : src->m_Resource.MipLevels - off < m_Resource.MipLevels ? "mip count"
                                                                                         : nullptr;
            if ( field != nullptr )
                return Common::MakeFormattedError<bool>(
                     "CopyLayersFrom: layer {} of '{}' is '{}' ({}x{}, format {}, {} mips), which differs from "
                     "the array ({}x{}, format {}, {} mips) in {}. Every layer of a texture array must be cooked "
                     "at one size and one format.",
                     i, m_Specification.Tag, ss.Tag, ss.Width, ss.Height, static_cast<uint32_t>( ss.Format ),
                     src->m_Resource.MipLevels, m_Specification.Width, m_Specification.Height,
                     static_cast<uint32_t>( m_Specification.Format ), m_Resource.MipLevels, field );
            vk[i]         = src;
            firstLevel[i] = off;
        }

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "CopyLayersFrom: no command buffer: {}",
                                                     cmdAlloc.GetError() );
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // The barriers' first scope is every earlier command on the queue (ALL_COMMANDS), so a frame still
        // sampling a source finishes before its layout moves, and the next frame finds it back in its own.
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_READ_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT );
        for ( size_t i = 0; i < vk.size(); ++i )
        {
            VulkanImage2D*      src      = vk[i];
            const VkImageLayout original = src->m_Resource.Layout;
            src->TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                                   VK_ACCESS_TRANSFER_READ_BIT );
            std::vector<VkImageCopy> regions;
            regions.reserve( m_Resource.MipLevels );
            uint32_t w = m_Specification.Width, h = m_Specification.Height;
            for ( uint32_t level = 0; level < m_Resource.MipLevels; ++level )
            {
                regions.push_back( VkImageCopy{ .srcSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                    .mipLevel       = firstLevel[i] + level,
                                                                    .baseArrayLayer = 0,
                                                                    .layerCount     = 1 },
                                                .dstSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                                    .mipLevel       = level,
                                                                    .baseArrayLayer = static_cast<uint32_t>( i ),
                                                                    .layerCount     = 1 },
                                                .extent         = { w, h, 1 } } );
                w = w > 1 ? w / 2 : 1;
                h = h > 1 ? h / 2 : 1;
            }
            vkCmdCopyImage( cmd, src->m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_Resource.Image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>( regions.size() ),
                            regions.data() );
            src->TransitionLayout( cmd, original == VK_IMAGE_LAYOUT_UNDEFINED ? src->GetDefaultLayout() : original,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT );
        }
        TransitionLayout( cmd, GetDefaultLayout(), VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT );
        // NOT WAITED FOR (FPS-CPU-3). Both sides are device images read only by later submissions on this
        // queue; the barriers above order the copy after every frame still sampling a source and before every
        // frame that samples the array. A source released by its owner right after this goes through the
        // deletion queue, which frees it only past a frame fence submitted after the copy.
        const auto submitted = SubmitWithoutWait( cmd );
        if ( !submitted.IsSuccess() )
            return Common::MakeFormattedError<bool>( "CopyLayersFrom: '{}': the copy's submit failed: {}",
                                                     m_Specification.Tag, submitted.GetError() );
        return BOOLSUCCESS;
    }

    // --- VulkanImageCube ---

    VulkanImageCube::VulkanImageCube( const Core::Formats::ImageCubeSpecification& spec ) : m_Specification( spec ) {}
    VulkanImageCube::~VulkanImageCube()
    {
        Release();
    }
    Common::BoolResultStr VulkanImageCube::Invalidate() { return RT_Invalidate(); }
    Common::BoolResultStr VulkanImageCube::RT_Invalidate() { Release(); return CreateResource(); }

    Common::BoolResultStr VulkanImageCube::Release()
    {
        DropGraphTexture(); // its views name the VkImage released below
        if ( !m_Resource.Image ) return BOOLSUCCESS;
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();
        allocator->RT_DestroyImage( m_Resource.Image, m_Resource.Allocation, m_Resource.ImageView, m_MipViews );
        m_Resource = {};
        m_MipViews.clear();
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImageCube::CreateResource()
    {
        auto vkDevice = SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )->GetVulkanLogicalDevice();
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )->GetVulkanAllocator().get();

        m_Resource.Format     = GetImageVulkanFormat( m_Specification.Format );
        m_Resource.MipLevels  = m_Specification.Mips;
        m_Resource.LayerCount = 6;
        m_Resource.Layout     = VK_IMAGE_LAYOUT_UNDEFINED;

        const uint32_t faceSize = m_Specification.FaceSize;

        // The specification names the FACE, so there is no division here for a caller to forget — but a
        // mip count past the face's chain is still an invalid vkCreateImage (VUID-...-00958) that surfaces
        // as a GPU fault / VK_ERROR_DEVICE_LOST far from the call site. Refuse it loudly with the numbers
        // instead: silently clamping would desync a caller that then walks mip views it asked for.
        const uint32_t maxMips = Core::Formats::MipChainLength( faceSize );
        if ( m_Specification.Mips > maxMips )
            return Common::MakeFormattedError<bool>(
                 "ImageCube '{}': {} mips requested but a {}-texel face supports at most {} "
                 "(VUID-VkImageCreateInfo-mipLevels-00958)",
                 m_Specification.Tag, m_Specification.Mips, faceSize, maxMips );

        VkImageLayout finalDefaultLayout = Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );

        VkImageCreateInfo info = {
             .sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
             .flags         = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
             .imageType     = VK_IMAGE_TYPE_2D,
             .format        = m_Resource.Format,
             .extent        = { faceSize, faceSize, 1 },
             .mipLevels     = m_Resource.MipLevels,
             .arrayLayers   = 6,
             .samples       = VK_SAMPLE_COUNT_1_BIT,
             .tiling        = VK_IMAGE_TILING_OPTIMAL,
             .usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
             .sharingMode   = VK_SHARING_MODE_EXCLUSIVE,
             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };

        // SAME RULE AS THE 2D PATH, AND THE CASE IT WAS WRITTEN FOR. A baked environment cube is created
        // with `Storage | Sample` because the three compute passes WRITE it; a cube read back off the
        // cache is BC6H and is only ever sampled, so `EnvironmentBake.cpp` drops the storage bit for it.
        // This is the line that says what happens if it ever stops doing so.
        if ( Core::Formats::IsBlockCompressed( m_Specification.Format ) &&
             ( m_Specification.Properties & Core::Formats::Storage ) != 0 )
        {
            return Common::MakeFormattedError<bool>(
                 "ImageCube '{}' asks for format {} as a storage image. A block-compressed format can only "
                 "be sampled and transferred: a shader cannot write a compressed block.",
                 m_Specification.Tag, static_cast<uint32_t>( m_Specification.Format ) );
        }

        if ( m_Specification.Properties & Core::Formats::Storage ) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;

        auto allocResult = allocator->RT_AllocateImage( m_Specification.Tag, info, VMA_MEMORY_USAGE_GPU_ONLY, m_Resource.Image );
        if ( !allocResult.IsSuccess() ) return Common::MakeError<bool>( allocResult.GetError() );
        m_Resource.Allocation = allocResult.GetValue();

        // ITS COST ON THE DEVICE, RECORDED WHERE THE ALLOCATION HAPPENS.
        //
        // THIS USED TO LIVE IN `Image2D::Create`, AND TWO FILES WENT AROUND IT. `VulkanFramebuffer.cpp`
        // builds its colour/depth attachments and its MSAA resolves with `std::make_shared<VulkanImage2D>`
        // directly (2 sites), and `VulkanFallbackTextures.cpp` does the same for 2D, cube and volume
        // fallbacks (5 sites) — seven images in all took a ledger row from the `Image` base constructor
        // and then never reported a size. The images that
        // skipped it are the BIGGEST ones the engine owns: the log's own line says "4 cascade(s) at
        // 2048x2048 ... = 320.0 MiB of attachments", and every one of those bytes was invisible to the
        // only memory figure the engine prints. That is why the ledger total was a floor over 36 of 602
        // rows on the world scene, and why `Image.hpp` claimed that every attachment goes through
        // `Image2D::Create` — a comment, not the code.
        //
        // Here it cannot be skipped: an image that did not run this line did not allocate. And the figure
        // is the allocator's, not a width x height x bytes-per-pixel product computed elsewhere — which
        // additionally is the number that stops existing the day a format is block-compressed.
        RecordDeviceBytes( VulkanAllocator::AllocationSize( m_Resource.Allocation ) );

        // The same six layers, viewed as a cube or as a cube array of this one cube
        // (ImageCubeSpecification::CubeArray).
        const VkImageViewType viewType =
             m_Specification.CubeArray ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
        m_Resource.ImageView = Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format,
                                                  VK_IMAGE_ASPECT_COLOR_BIT, viewType, 6, m_Resource.MipLevels );
        m_Resource.Sampler = Utils::AcquireSampler( Utils::SamplerFilterPolicy::Global );

        for ( uint32_t i = 0; i < m_Resource.MipLevels; ++i )
            m_MipViews.push_back( Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format,
                                                     VK_IMAGE_ASPECT_COLOR_BIT, viewType, 6, 1, i ) );

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "VulkanImageCube::CreateResource: no command buffer: {}",
                                                     cmdAlloc.GetError() );
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // ── THE PIXELS, IF THE CALLER BROUGHT ANY ────────────────────────────────────────────────
        //
        // A CUBE USED TO DROP THEM HERE, SILENTLY. `UploadData` was an empty body and nothing called it,
        // so `ImageCubeSpecification::Data` was a field the backend read and discarded — both ends of the
        // chain looked right and the link between them lost everything. The census that exists because of
        // it is the `Levels` table: a cube's level is six images, and the ONLY legal way to name them is
        // a span each.
        const bool hasPixels = Core::Formats::HasData( m_Specification.Data ) && !m_Specification.Levels.empty();
        if ( Core::Formats::HasData( m_Specification.Data ) && m_Specification.Levels.empty() )
        {
            // NAMED, NOT IGNORED. This is the exact shape that used to be legal and silent.
            (void)SubmitWithoutWait( cmd );
            return Common::MakeFormattedError<bool>(
                 "ImageCube '{}' was given {} bytes of pixel data and no level table. A cube's level is six "
                 "images and there is no order to assume: fill ImageCubeSpecification::Levels, indexed "
                 "level * 6 + face.",
                 m_Specification.Tag, Core::Formats::GetPixelDataSize( m_Specification.Data ) );
        }

        VkBuffer      staging      = VK_NULL_HANDLE;
        VmaAllocation stagingAlloc = nullptr;
        if ( hasPixels )
        {
            const size_t expected =
                 static_cast<size_t>( m_Resource.MipLevels ) * Core::Formats::kImageCubeLayerCount;
            if ( m_Specification.Levels.size() != expected )
            {
                (void)SubmitWithoutWait( cmd );
                return Common::MakeFormattedError<bool>(
                     "ImageCube '{}': {} mips x {} faces is {} spans and the table has {}.", m_Specification.Tag,
                     m_Resource.MipLevels, Core::Formats::kImageCubeLayerCount, expected,
                     m_Specification.Levels.size() );
            }

            const uint64_t     size  = Core::Formats::GetPixelDataSize( m_Specification.Data );
            VkBufferCreateInfo bInfo = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .size  = size,
                                         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
            const auto         stagingResult =
                 allocator->RT_AllocateBuffer( "CubeStaging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
            if ( !stagingResult.IsSuccess() )
            {
                (void)SubmitWithoutWait( cmd );
                return Common::MakeFormattedError<bool>( "ImageCube '{}': {} byte staging buffer failed: {}",
                                                         m_Specification.Tag, size, stagingResult.GetError() );
            }
            stagingAlloc = stagingResult.GetValue();
            {
                MappedMemory staged = allocator->MapMemory( stagingAlloc );
                const auto   wrote =
                     staged.Write( Utils::GetPixelDataPtr( m_Specification.Data ), static_cast<size_t>( size ) );
                if ( !wrote.IsSuccess() )
                {
                    allocator->RT_DestroyBuffer( staging, stagingAlloc );
                    (void)SubmitWithoutWait( cmd );
                    return Common::MakeFormattedError<bool>( "ImageCube '{}': {}", m_Specification.Tag,
                                                             wrote.GetError() );
                }
            }

            TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
            UploadData( cmd, staging );
        }

        TransitionLayout( cmd, finalDefaultLayout );
        const auto submitted = SubmitWithoutWait( cmd, allocator, staging, stagingAlloc );
        if ( !submitted.IsSuccess() )
            return Common::MakeFormattedError<bool>( "ImageCube '{}': the creation upload was not submitted: {}",
                                                     m_Specification.Tag, submitted.GetError() );

        return Common::MakeSuccess( true );
    }

    void VulkanImageCube::UploadData( VkCommandBuffer cmd, VkBuffer stagingBuffer )
    {
        // ONE REGION PER (LEVEL, FACE), ALL OUT OF ONE BUFFER — the same shape `VulkanImage2D` uses for a
        // supplied chain, with the array layer as the second axis. `baseArrayLayer` indexes the face in
        // the order `VkImageCreateInfo` defines it (+X -X +Y -Y +Z -Z), which is the order the container
        // stores and therefore the order nobody permutes on the way through.
        std::vector<VkBufferImageCopy> regions;
        regions.reserve( m_Specification.Levels.size() );

        uint32_t side = m_Specification.FaceSize;
        for ( uint32_t level = 0; level < m_Resource.MipLevels; ++level )
        {
            for ( uint32_t face = 0; face < Core::Formats::kImageCubeLayerCount; ++face )
            {
                const size_t row = static_cast<size_t>( level ) * Core::Formats::kImageCubeLayerCount + face;
                regions.push_back(
                     VkBufferImageCopy{ .bufferOffset     = m_Specification.Levels[row].ByteOffset,
                                        .imageSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                              .mipLevel       = level,
                                                              .baseArrayLayer = face,
                                                              .layerCount     = 1 },
                                        .imageExtent      = { side, side, 1 } } );
            }
            side = side > 1u ? side / 2u : 1u;
        }

        vkCmdCopyBufferToImage( cmd, stagingBuffer, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                static_cast<uint32_t>( regions.size() ), regions.data() );
    }

    Common::ResultStr<std::shared_ptr<ImageReadback>> VulkanImageCube::RT_BeginReadAllLevels()
    {
        // THE OTHER DIRECTION, AND THE ONE THE BAKE NEEDS. `Image2D::ReadPixelsRGBA8` is deliberately the
        // only readback in the engine and it CONVERTS to RGBA8 for a thumbnail; that is the wrong answer
        // for an environment cube, whose whole content is radiance outside [0,1]. This one converts
        // nothing: it hands back the image's own bytes, in the image's own format, laid out TIGHTLY and
        // in TABLE ORDER — level 0's six faces, then level 1's — which is exactly what
        // `Serialization::BuildLevelTable` takes.
        //
        // AND IT DOES NOT WAIT (AL1-3). The copy is submitted behind the bake and nobody blocks on it: the
        // environment is already in use from the GPU cubes, and the bytes are for the NEXT run's cache. The
        // caller polls the returned readback and hands it to a worker, as TH3's thumbnail capture does —
        // one readback mechanism, two formats.
        if ( m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<std::shared_ptr<ImageReadback>>(
                 "ImageCube '{}': RT_BeginReadAllLevels before the image exists", m_Specification.Tag );

        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                              ->GetVulkanAllocator()
                              .get();

        std::vector<VkBufferImageCopy> regions;
        regions.reserve( static_cast<size_t>( m_Resource.MipLevels ) * Core::Formats::kImageCubeLayerCount );

        uint64_t at   = 0;
        uint32_t side = m_Specification.FaceSize;
        for ( uint32_t level = 0; level < m_Resource.MipLevels; ++level )
        {
            const uint64_t one = Core::Formats::CalculateImageSize( side, side, m_Specification.Format );
            for ( uint32_t face = 0; face < Core::Formats::kImageCubeLayerCount; ++face )
            {
                regions.push_back(
                     VkBufferImageCopy{ .bufferOffset     = at,
                                        .imageSubresource = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                              .mipLevel       = level,
                                                              .baseArrayLayer = face,
                                                              .layerCount     = 1 },
                                        .imageExtent      = { side, side, 1 } } );
                at += one;
            }
            side = side > 1u ? side / 2u : 1u;
        }

        VkBuffer           staging = VK_NULL_HANDLE;
        VkBufferCreateInfo bInfo   = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size  = at,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        const auto         allocRes =
             allocator->RT_AllocateBuffer( "CubeReadback", bInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, staging );
        if ( !allocRes.IsSuccess() )
            return Common::MakeFormattedError<std::shared_ptr<ImageReadback>>(
                 "ImageCube '{}': {} byte readback buffer failed: {}", m_Specification.Tag, at,
                 allocRes.GetError() );
        const VmaAllocation stagingAlloc = allocRes.GetValue();

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<std::shared_ptr<ImageReadback>>(
                 "ImageCube '{}': RT_BeginReadAllLevels has no command buffer: {}", m_Specification.Tag,
                 cmdAlloc.GetError() );
        }
        const VkCommandBuffer cmd     = cmdAlloc.GetValue();
        const VkImageLayout   restore = m_Resource.Layout;
        // Whole-queue dependencies instead of a device idle, exactly as BeginReadbackRGBA8 argues.
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT );
        vkCmdCopyImageToBuffer( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging,
                                static_cast<uint32_t>( regions.size() ), regions.data() );
        // The fence alone does not make the copy visible to a host read on the worker.
        const VkBufferMemoryBarrier toHost = { .sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                               .pNext               = nullptr,
                                               .srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT,
                                               .dstAccessMask       = VK_ACCESS_HOST_READ_BIT,
                                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                               .buffer              = staging,
                                               .offset              = 0,
                                               .size                = VK_WHOLE_SIZE };
        vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                              &toHost, 0, nullptr );
        TransitionLayout(
             cmd, restore == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : restore,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
             VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT );
        auto submitted = CommandBufferAllocator::GetInstance().RT_SubmitCommandBufferGraphic( cmd );
        if ( !submitted.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<std::shared_ptr<ImageReadback>>(
                 "ImageCube '{}': RT_BeginReadAllLevels: {}", m_Specification.Tag, submitted.GetError() );
        }
        return Common::MakeSuccess<std::shared_ptr<ImageReadback>>( std::make_shared<VulkanImageReadback>(
             staging, stagingAlloc, at, std::size_t{ 0 }, std::nullopt, submitted.GetValue() ) );
    }

    Common::BoolResultStr VulkanImageCube::RT_ClearToColor( float r, float g, float b, float a )
    {
        if ( m_Resource.Image == VK_NULL_HANDLE )
            return Common::MakeFormattedError<bool>( "ImageCube '{}': RT_ClearToColor before the image exists",
                                                     m_Specification.Tag );

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "ImageCube '{}': RT_ClearToColor has no command buffer: {}",
                                                     m_Specification.Tag, cmdAlloc.GetError() );

        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // The layout the image is meant to live in, restored afterwards: a clear is a transfer and the
        // sampler wants SHADER_READ_ONLY back. Leaving it in TRANSFER_DST would be a descriptor pointing at
        // a layout no shader may read, which validation catches and a release build does not.
        const VkImageLayout restore = m_Resource.Layout;
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );

        const VkClearColorValue       colour = { { r, g, b, a } };
        const VkImageSubresourceRange range  = { .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                                                 .baseMipLevel   = 0,
                                                 .levelCount     = m_Resource.MipLevels,
                                                 .baseArrayLayer = 0,
                                                 .layerCount     = 6 };
        vkCmdClearColorImage( cmd, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range );

        TransitionLayout( cmd, restore );
        const auto submitted = SubmitWithoutWait( cmd );
        if ( !submitted.IsSuccess() )
            return Common::MakeFormattedError<bool>( "ImageCube '{}': RT_ClearToColor was not submitted: {}",
                                                     m_Specification.Tag, submitted.GetError() );

        return Common::MakeSuccess( true );
    }

    void VulkanImageCube::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout, uint32_t mip )
    {
        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, m_Resource.Format,
                                                               m_Resource.Layout, newLayout, 6,
                                                               mip == 0 ? m_Resource.MipLevels : 1 );
        m_Resource.Layout = newLayout;
    }

    void VulkanImageCube::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout,
                                            VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                                            VkAccessFlags srcAccess, VkAccessFlags dstAccess )
    {
        VkImageSubresourceRange range{ .aspectMask     = GetImageVulkanAspect( m_Specification.Format ),
                                       .baseMipLevel   = 0,
                                       .levelCount     = m_Resource.MipLevels,
                                       .baseArrayLayer = 0,
                                       .layerCount     = 6 };
        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, srcAccess, dstAccess,
                                                               m_Resource.Layout, newLayout, srcStage, dstStage,
                                                               range );
        m_Resource.Layout = newLayout;
    }

    VkImageLayout VulkanImageCube::GetDefaultLayout() const
    {
        return Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );
    }

    VkImageView VulkanImageCube::GetMipView( uint32_t level ) const
    {
        return m_MipViews[level];
    }

    // --- VulkanImage3D ---

    VulkanImage3D::VulkanImage3D( const Core::Formats::Image3DSpecification& spec ) : m_Specification( spec )
    {
    }
    VulkanImage3D::~VulkanImage3D()
    {
        Release();
    }
    Common::BoolResultStr VulkanImage3D::Invalidate()
    {
        return RT_Invalidate();
    }
    Common::BoolResultStr VulkanImage3D::RT_Invalidate()
    {
        Release();
        return CreateResource();
    }

    Common::BoolResultStr VulkanImage3D::Release()
    {
        DropGraphTexture(); // its views name the VkImage released below
        if ( !m_Resource.Image )
            return BOOLSUCCESS;
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                              ->GetVulkanAllocator()
                              .get();
        // Deferred by frame number inside the allocator, so a volume released while a frame that still
        // references it is in flight is destroyed only once the GPU is done with it.
        allocator->RT_DestroyImage( m_Resource.Image, m_Resource.Allocation, m_Resource.ImageView, m_MipViews );
        m_Resource = {};
        m_MipViews.clear();
        return BOOLSUCCESS;
    }

    Common::BoolResultStr VulkanImage3D::CreateResource()
    {
        if ( m_Specification.Width == 0 || m_Specification.Height == 0 || m_Specification.Depth == 0 )
            return Common::MakeFormattedError<bool>( "Image3D '{}': zero extent {}x{}x{}", m_Specification.Tag,
                                                     m_Specification.Width, m_Specification.Height,
                                                     m_Specification.Depth );

        // A volume is a sampled/storage texture, never an attachment: Vulkan cannot render into a 3D image
        // without a layered framebuffer, which the engine does not create. Refuse loudly rather than
        // produce an image whose usage flags silently do not match how it is bound.
        if ( !( m_Specification.Properties & ( Core::Formats::Storage | Core::Formats::Sample ) ) )
            return Common::MakeFormattedError<bool>(
                 "Image3D '{}': Properties must request Storage and/or Sample (got {})", m_Specification.Tag,
                 static_cast<uint32_t>( m_Specification.Properties ) );

        auto vkDevice =
             SP_CAST( VulkanLogicalDevice, EngineContext::GetInstance().GetDevice() )->GetVulkanLogicalDevice();
        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                              ->GetVulkanAllocator()
                              .get();

        m_Resource.Format     = GetImageVulkanFormat( m_Specification.Format );
        m_Resource.MipLevels  = 1;
        m_Resource.LayerCount = 1;
        m_Resource.Layout     = VK_IMAGE_LAYOUT_UNDEFINED;

        const VkImageLayout finalDefaultLayout =
             Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );

        VkImageCreateInfo info = {
             .sType     = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
             .imageType = VK_IMAGE_TYPE_3D,
             .format    = m_Resource.Format,
             .extent    = { m_Specification.Width, m_Specification.Height, m_Specification.Depth },
             .mipLevels = 1,
             // A 3D image has exactly one layer: its slices are the depth extent, not array elements.
             .arrayLayers = 1,
             .samples     = VK_SAMPLE_COUNT_1_BIT,
             .tiling      = VK_IMAGE_TILING_OPTIMAL,
             .usage =
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
             .sharingMode   = VK_SHARING_MODE_EXCLUSIVE,
             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };

        if ( m_Specification.Properties & Core::Formats::Storage )
            info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;

        auto allocResult =
             allocator->RT_AllocateImage( m_Specification.Tag, info, VMA_MEMORY_USAGE_GPU_ONLY, m_Resource.Image );
        if ( !allocResult.IsSuccess() )
            return Common::MakeError<bool>( allocResult.GetError() );
        m_Resource.Allocation = allocResult.GetValue();

        // ITS COST ON THE DEVICE, RECORDED WHERE THE ALLOCATION HAPPENS.
        //
        // THIS USED TO LIVE IN `Image2D::Create`, AND TWO FILES WENT AROUND IT. `VulkanFramebuffer.cpp`
        // builds its colour/depth attachments and its MSAA resolves with `std::make_shared<VulkanImage2D>`
        // directly (2 sites), and `VulkanFallbackTextures.cpp` does the same for 2D, cube and volume
        // fallbacks (5 sites) — seven images in all took a ledger row from the `Image` base constructor
        // and then never reported a size. The images that
        // skipped it are the BIGGEST ones the engine owns: the log's own line says "4 cascade(s) at
        // 2048x2048 ... = 320.0 MiB of attachments", and every one of those bytes was invisible to the
        // only memory figure the engine prints. That is why the ledger total was a floor over 36 of 602
        // rows on the world scene, and why `Image.hpp` claimed that every attachment goes through
        // `Image2D::Create` — a comment, not the code.
        //
        // Here it cannot be skipped: an image that did not run this line did not allocate. And the figure
        // is the allocator's, not a width x height x bytes-per-pixel product computed elsewhere — which
        // additionally is the number that stops existing the day a format is block-compressed.
        RecordDeviceBytes( VulkanAllocator::AllocationSize( m_Resource.Allocation ) );

        // Name the VkImage as well as the VMA allocation, so a capture lists "SkyTransmittanceLut" rather
        // than a nameless 128x128x128 volume.
        if ( !m_Specification.Tag.empty() )
            VKUtils::SetDebugUtilsObjectName( vkDevice, VK_OBJECT_TYPE_IMAGE, m_Specification.Tag,
                                              m_Resource.Image );

        const VkImageAspectFlags aspect = GetImageVulkanAspect( m_Specification.Format );

        m_Resource.ImageView = Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format, aspect,
                                                  VK_IMAGE_VIEW_TYPE_3D, 1, 1 );
        // ComputePipeline::SetOutput binds GetMipView( mip ); a volume has one level, so the mip view IS
        // the whole-image view. Kept in the vector so Release() hands it to the same deletion queue.
        m_MipViews.push_back( Utils::CreateView( vkDevice, m_Resource.Image, m_Resource.Format, aspect,
                                                 VK_IMAGE_VIEW_TYPE_3D, 1, 1 ) );

        if ( m_Specification.Properties & Core::Formats::Sample )
            m_Resource.Sampler = Utils::AcquireSampler( Utils::SamplerFilterPolicy::AlwaysLinear );

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
            return Common::MakeFormattedError<bool>( "VulkanImage3D::CreateResource: no command buffer: {}",
                                                     cmdAlloc.GetError() );
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        if ( Core::Formats::HasData( m_Specification.Data ) )
        {
            const uint64_t size = Core::Formats::CalculateImageSize(
                 m_Specification.Width, m_Specification.Height, m_Specification.Depth, m_Specification.Format );

            VkBuffer           staging;
            VmaAllocation      stagingAlloc;
            VkBufferCreateInfo bInfo = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .size  = size,
                                         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
            auto               stagingResult =
                 allocator->RT_AllocateBuffer( "VolumeStaging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
            if ( !stagingResult.IsSuccess() )
            {
                (void)SubmitWithoutWait( cmd );
                return Common::MakeFormattedError<bool>( "Image3D '{}': {} byte staging buffer failed: {}",
                                                         m_Specification.Tag, size, stagingResult.GetError() );
            }
            stagingAlloc = stagingResult.GetValue();

            {
                MappedMemory staged = allocator->MapMemory( stagingAlloc );
                const auto   wrote =
                     staged.Write( Utils::GetPixelDataPtr( m_Specification.Data ), static_cast<size_t>( size ) );
                if ( !wrote.IsSuccess() )
                {
                    allocator->RT_DestroyBuffer( staging, stagingAlloc );
                    (void)SubmitWithoutWait( cmd );
                    return Common::MakeFormattedError<bool>( "Image3D '{}': {}", m_Specification.Tag,
                                                             wrote.GetError() );
                }
            }

            TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );

            // One copy for the whole volume: bufferRowLength/bufferImageHeight stay 0, meaning the source
            // is tightly packed at the image's own extent — which is what CalculateImageSize sized.
            VkBufferImageCopy copy = {
                 .imageSubresource = { .aspectMask = aspect, .layerCount = 1 },
                 .imageExtent      = { m_Specification.Width, m_Specification.Height, m_Specification.Depth } };
            vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                    &copy );

            TransitionLayout( cmd, finalDefaultLayout );

            const auto submitted = SubmitWithoutWait( cmd, allocator, staging, stagingAlloc );
            if ( !submitted.IsSuccess() )
                return Common::MakeFormattedError<bool>( "Image3D '{}': the volume upload was not submitted: {}",
                                                         m_Specification.Tag, submitted.GetError() );
        }
        else
        {
            TransitionLayout( cmd, finalDefaultLayout );
            const auto submitted = SubmitWithoutWait( cmd );
            if ( !submitted.IsSuccess() )
                return Common::MakeFormattedError<bool>(
                     "Image3D '{}': the initial transition was not submitted: {}", m_Specification.Tag,
                     submitted.GetError() );
        }

        return Common::MakeSuccess( true );
    }

    void VulkanImage3D::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout, uint32_t mip )
    {
        // `mip` selects a sub-range on the 2D and cube paths; a volume has exactly one level, so the only
        // meaningful value is 0. Refuse anything else instead of transitioning the wrong subresource and
        // then tracking a layout the image is not actually in.
        DESERT_VERIFY( mip == 0, "Image3D has exactly one mip level" );

        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, m_Resource.Format,
                                                               m_Resource.Layout, newLayout, 1, 1 );
        m_Resource.Layout = newLayout;
    }

    void VulkanImage3D::TransitionLayout( VkCommandBuffer cmd, VkImageLayout newLayout,
                                          VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                                          VkAccessFlags srcAccess, VkAccessFlags dstAccess )
    {
        VkImageSubresourceRange range{ .aspectMask     = GetImageVulkanAspect( m_Specification.Format ),
                                       .baseMipLevel   = 0,
                                       .levelCount     = 1,
                                       .baseArrayLayer = 0,
                                       .layerCount     = 1 };
        Graphic::API::Vulkan::Utils::InsertImageMemoryBarrier( cmd, m_Resource.Image, srcAccess, dstAccess,
                                                               m_Resource.Layout, newLayout, srcStage, dstStage,
                                                               range );
        m_Resource.Layout = newLayout;
    }

    Common::BoolResultStr VulkanImage3D::WriteRegions( const std::vector<RegionWrite>& regions )
    {
        if ( regions.empty() )
            return BOOLSUCCESS;
        if ( !m_Resource.Image )
            return Common::MakeFormattedError<bool>( "Image3D '{}': WriteRegions on an image with no resource",
                                                     m_Specification.Tag );

        // EVERY BOX IS CHECKED BEFORE ANYTHING IS RECORDED, so a refusal writes nothing at all rather than
        // the boxes that happened to come before the bad one.
        uint64_t total = 0;
        for ( const RegionWrite& r : regions )
        {
            const bool inside = r.Width > 0 && r.Height > 0 && r.Depth > 0 &&
                                uint64_t( r.X ) + r.Width <= m_Specification.Width &&
                                uint64_t( r.Y ) + r.Height <= m_Specification.Height &&
                                uint64_t( r.Z ) + r.Depth <= m_Specification.Depth;
            if ( !inside )
                return Common::MakeFormattedError<bool>(
                     "Image3D '{}': box {}x{}x{} at ({}, {}, {}) is outside the {}x{}x{} image",
                     m_Specification.Tag, r.Width, r.Height, r.Depth, r.X, r.Y, r.Z, m_Specification.Width,
                     m_Specification.Height, m_Specification.Depth );
            const uint64_t expected =
                 Core::Formats::CalculateImageSize( r.Width, r.Height, r.Depth, m_Specification.Format );
            if ( r.Bytes == nullptr || r.Size != expected )
                return Common::MakeFormattedError<bool>( "Image3D '{}': box {}x{}x{} carries {} bytes, needs {}",
                                                         m_Specification.Tag, r.Width, r.Height, r.Depth, r.Size,
                                                         expected );
            total += expected;
        }

        auto allocator = SP_CAST( VulkanContext, EngineContext::GetInstance().GetRendererContext() )
                              ->GetVulkanAllocator()
                              .get();

        VkBuffer           staging;
        VkBufferCreateInfo bInfo = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                     .size  = total,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
        auto               stagingResult =
             allocator->RT_AllocateBuffer( "VolumeRegionStaging", bInfo, VMA_MEMORY_USAGE_CPU_TO_GPU, staging );
        if ( !stagingResult.IsSuccess() )
            return Common::MakeFormattedError<bool>( "Image3D '{}': {} byte staging buffer failed: {}",
                                                     m_Specification.Tag, total, stagingResult.GetError() );
        const VmaAllocation stagingAlloc = stagingResult.GetValue();

        const VkImageAspectFlags       aspect = GetImageVulkanAspect( m_Specification.Format );
        std::vector<VkBufferImageCopy> copies;
        copies.reserve( regions.size() );
        {
            // The boxes are laid end to end in one buffer and copied by one command, one region each.
            std::vector<unsigned char> packed;
            packed.reserve( static_cast<size_t>( total ) );
            for ( const RegionWrite& r : regions )
            {
                copies.push_back(
                     VkBufferImageCopy{ .bufferOffset     = static_cast<VkDeviceSize>( packed.size() ),
                                        .imageSubresource = { .aspectMask = aspect, .layerCount = 1 },
                                        .imageOffset = { static_cast<int32_t>( r.X ), static_cast<int32_t>( r.Y ),
                                                         static_cast<int32_t>( r.Z ) },
                                        .imageExtent = { r.Width, r.Height, r.Depth } } );
                packed.insert( packed.end(), r.Bytes, r.Bytes + r.Size );
            }
            MappedMemory staged = allocator->MapMemory( stagingAlloc );
            const auto   wrote  = staged.Write( packed.data(), packed.size() );
            if ( !wrote.IsSuccess() )
            {
                allocator->RT_DestroyBuffer( staging, stagingAlloc );
                return Common::MakeFormattedError<bool>( "Image3D '{}': {}", m_Specification.Tag,
                                                         wrote.GetError() );
            }
        }

        const auto cmdAlloc = CommandBufferAllocator::GetInstance().RT_AllocateCommandBufferGraphic( true );
        if ( !cmdAlloc.IsSuccess() )
        {
            allocator->RT_DestroyBuffer( staging, stagingAlloc );
            return Common::MakeFormattedError<bool>( "VulkanImage3D::WriteRegions: no command buffer: {}",
                                                     cmdAlloc.GetError() );
        }
        const VkCommandBuffer cmd = cmdAlloc.GetValue();

        // ALL_COMMANDS IN THE FIRST SCOPE: every frame submitted to this queue before the write — including
        // ones still sampling the texels about to be overwritten — finishes its reads first (write after
        // read needs an execution dependency only). The second barrier makes the copy visible to every
        // shader stage submitted after it, and returns the image to the layout the graph expects.
        const VkImageLayout restingLayout = GetDefaultLayout();
        TransitionLayout( cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT );
        vkCmdCopyBufferToImage( cmd, staging, m_Resource.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                static_cast<uint32_t>( copies.size() ), copies.data() );
        TransitionLayout( cmd, restingLayout, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT );

        // SUBMITTED, NOT WAITED FOR (FPS-CPU-2; UE's deferred texture update): the bricks and cloud boxes
        // stream in while the camera moves, and a blocking flush here made every streaming frame wait for the
        // whole GPU queue ahead of it. The barriers above are the entire dependency: ALL_COMMANDS in the first
        // scope covers every earlier submission's reads, the second barrier every later submission's. The
        // staging copy is released once the fence is seen signalled (CollectFinished, every frame).
        const auto submitted = SubmitWithoutWait( cmd, allocator, staging, stagingAlloc );
        if ( !submitted.IsSuccess() )
            return Common::MakeFormattedError<bool>( "Image3D '{}': region upload submit failed: {}",
                                                     m_Specification.Tag, submitted.GetError() );
        return BOOLSUCCESS;
    }

    VkImageLayout VulkanImage3D::GetDefaultLayout() const
    {
        return Utils::GetDefaultLayout( m_Specification.Format, m_Specification.Properties );
    }

    VkImageView VulkanImage3D::GetMipView( uint32_t level ) const
    {
        // Single-level by construction; anything else is a caller bug worth naming rather than an
        // out-of-range read of m_MipViews.
        DESERT_VERIFY( level == 0, "Image3D has exactly one mip level" );
        return m_MipViews[0];
    }

    // --- Live sampler recreation (texture-filter setting change) ---

    // The state the setting now names, from the device's cache. Nothing is destroyed: the previous sampler is
    // the cache's too and stays valid for any descriptor that still names it (VulkanSamplerCache).
    static void RecreateSamplerImpl( VulkanImageResource& res, Utils::SamplerFilterPolicy policy )
    {
        res.Sampler = Utils::AcquireSampler( policy );
    }

    void VulkanImage2D::RecreateSampler()
    {
        RecreateSamplerImpl( m_Resource, Utils::FilterPolicyOf( m_Specification.Properties ) );
        m_ResourceGeneration = NextResourceGeneration();
    }
    void VulkanImageCube::RecreateSampler()
    {
        RecreateSamplerImpl( m_Resource, Utils::SamplerFilterPolicy::Global );
    }
    // A volume keeps LINEAR through a filter change too — this is the call that would otherwise undo it,
    // since Renderer::RecreateImageSamplers walks EVERY registered image when the setting moves.
    void VulkanImage3D::RecreateSampler()
    {
        if ( m_Resource.Sampler )
            RecreateSamplerImpl( m_Resource, Utils::SamplerFilterPolicy::AlwaysLinear );
    }

    // --- Slot samplers (MAT1s) ---
    //
    // A material slot that states a non-default SamplerState (clamp, mirror, nearest) does not use the image's own
    // sampler; it takes the one for its state from the device's sampler cache. The state carries the global
    // texture filter, so a filter change names a new sampler instead of recreating one a descriptor still uses.
    VkSampler AcquireSlotSampler( const Core::Formats::SamplerState& state )
    {
        return Utils::AcquireSampler( Utils::SamplerFilterPolicy::Global, state );
    }
} // namespace Desert::Graphic::API::Vulkan
