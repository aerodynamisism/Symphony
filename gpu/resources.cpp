/* Resource management implementation */
#include "resources.hpp"
#include "renderer.hpp"
#include <cstdio>
#include <cstring>

namespace p2gpu {

ResourceManager::ResourceManager(Renderer* renderer) : renderer_(renderer) {}

ResourceManager::~ResourceManager() {
    clearAllResources();
}

bool ResourceManager::initialize(Renderer* renderer) {
    renderer_ = renderer;
    return true;
}

VulkanBuffer ResourceManager::createBufferResource(const GcnResourceDescriptor& desc,
                                                   const uint8_t* guest_memory) {
    uint64_t base;
    uint32_t num_records;
    VkFormat format;
    uint32_t stride;

    if (!parseBufferDescriptor(desc, base, num_records, format, stride)) {
        return VulkanBuffer();
    }

    VkDeviceSize size = num_records * stride;
    VulkanBuffer buffer = renderer_->createBuffer(size,
                                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (buffer.buffer && guest_memory) {
        // Upload data from guest memory
        const uint8_t* src = guest_memory + (base - 0); // Adjust based on mapping
        renderer_->updateBuffer(buffer, src, size);
    }

    return buffer;
}

VulkanImage ResourceManager::createImageResource(const GcnResourceDescriptor& desc,
                                                 const uint8_t* guest_memory) {
    uint64_t base;
    uint32_t width, height, depth, array_size, mip_levels;
    VkFormat format;
    GcnTiling tiling;

    if (!parseImageDescriptor(desc, base, width, height, depth, array_size, mip_levels,
                              format, tiling)) {
        return VulkanImage();
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depth > 1) usage |= VK_IMAGE_USAGE_STORAGE_BIT;

    VulkanImage image = renderer_->createImage(width, height, format, usage,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                               mip_levels, array_size);

    if (image.image && guest_memory) {
        // Upload data from guest memory
        // For simplicity, assume single mip level
        updateImageFromGuest(&image, guest_memory, base);
    }

    return image;
}

VulkanImage ResourceManager::createImageResource(const GcnResourceDescriptor& desc,
                                                 VkFormat format,
                                                 uint32_t width, uint32_t height,
                                                 uint32_t depth, uint32_t array_size,
                                                 uint32_t mip_levels,
                                                 const uint8_t* guest_memory) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depth > 1) usage |= VK_IMAGE_USAGE_STORAGE_BIT;

    VulkanImage image = renderer_->createImage(width, height, format, usage,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                               mip_levels, array_size);

    if (image.image && guest_memory) {
        updateImageFromGuest(&image, guest_memory, desc.base_address);
    }

    return image;
}

VkSampler ResourceManager::createSampler(const GcnSamplerDescriptor& desc) {
    VkSamplerCreateInfo info = {};
    if (!parseSamplerDescriptor(desc, info)) {
        return VK_NULL_HANDLE;
    }

    VkSampler sampler;
    vkCreateSampler(renderer_->config().device, &info, nullptr, &sampler);
    return sampler;
}

VulkanBuffer* ResourceManager::getOrCreateBuffer(uint64_t gpu_addr,
                                                 const GcnResourceDescriptor& desc,
                                                 const uint8_t* guest_memory) {
    std::lock_guard<std::mutex> lock(cache_mutex_);

    auto it = buffers_.find(gpu_addr);
    if (it != buffers_.end()) {
        it->second.last_frame_used = frame_counter_;
        return &it->second.buffer;
    }

    VulkanBuffer buffer = createBufferResource(desc, guest_memory);
    if (!buffer.buffer) return nullptr;

    BufferEntry entry;
    entry.buffer = buffer;
    entry.gpu_addr = gpu_addr;
    entry.last_frame_used = frame_counter_;

    auto result = buffers_.emplace(gpu_addr, std::move(entry));
    return &result.first->second.buffer;
}

VulkanImage* ResourceManager::getOrCreateImage(uint64_t gpu_addr,
                                               const GcnResourceDescriptor& desc,
                                               const uint8_t* guest_memory) {
    std::lock_guard<std::mutex> lock(cache_mutex_);

    auto it = images_.find(gpu_addr);
    if (it != images_.end()) {
        it->second.last_frame_used = frame_counter_;
        return &it->second.image;
    }

    VulkanImage image = createImageResource(desc, guest_memory);
    if (!image.image) return nullptr;

    ImageEntry entry;
    entry.image = image;
    entry.gpu_addr = gpu_addr;
    entry.last_frame_used = frame_counter_;

    auto result = images_.emplace(gpu_addr, std::move(entry));
    return &result.first->second.image;
}

VkSampler ResourceManager::getOrCreateSampler(uint64_t gpu_addr,
                                              const GcnSamplerDescriptor& desc) {
    std::lock_guard<std::mutex> lock(cache_mutex_);

    auto it = samplers_.find(gpu_addr);
    if (it != samplers_.end()) {
        it->second.last_frame_used = frame_counter_;
        return it->second.sampler;
    }

    VkSampler sampler = createSampler(desc);
    if (!sampler) return VK_NULL_HANDLE;

    SamplerEntry entry;
    entry.sampler = sampler;
    entry.gpu_addr = gpu_addr;
    entry.last_frame_used = frame_counter_;

    auto result = samplers_.emplace(gpu_addr, std::move(entry));
    return result.first->second.sampler;
}

void ResourceManager::updateBufferFromGuest(VulkanBuffer* buffer, const uint8_t* guest_memory,
                                            uint64_t, size_t size) {
    if (buffer && buffer->mapped && guest_memory) {
        renderer_->updateBuffer(*buffer, guest_memory, size);
    }
}

void ResourceManager::updateImageFromGuest(VulkanImage* image, const uint8_t* guest_memory,
                                           uint64_t gpu_addr) {
    if (image && image->image && guest_memory) {
        // Simplified: assume RGBA8, single mip
        renderer_->updateImageFromGuest(*image, guest_memory, gpu_addr);
    }
}

VulkanBuffer* ResourceManager::findBuffer(uint64_t gpu_addr) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = buffers_.find(gpu_addr);
    return it != buffers_.end() ? &it->second.buffer : nullptr;
}

VulkanImage* ResourceManager::findImage(uint64_t gpu_addr) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = images_.find(gpu_addr);
    return it != images_.end() ? &it->second.image : nullptr;
}

VkSampler ResourceManager::findSampler(uint64_t gpu_addr) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = samplers_.find(gpu_addr);
    return it != samplers_.end() ? it->second.sampler : VK_NULL_HANDLE;
}

VkFormat ResourceManager::gcnFormatToVulkan(GcnFormat format) {
    switch (format) {
        case GcnFormat::R8_UNORM: return VK_FORMAT_R8_UNORM;
        case GcnFormat::R8_SNORM: return VK_FORMAT_R8_SNORM;
        case GcnFormat::R8_UINT: return VK_FORMAT_R8_UINT;
        case GcnFormat::R8_SINT: return VK_FORMAT_R8_SINT;
        case GcnFormat::R16_UNORM: return VK_FORMAT_R16_UNORM;
        case GcnFormat::R16_SNORM: return VK_FORMAT_R16_SNORM;
        case GcnFormat::R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
        case GcnFormat::R32_UINT: return VK_FORMAT_R32_UINT;
        case GcnFormat::R32_SINT: return VK_FORMAT_R32_SINT;
        case GcnFormat::R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case GcnFormat::R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case GcnFormat::R8G8_SNORM: return VK_FORMAT_R8G8_SNORM;
        case GcnFormat::R8G8_UINT: return VK_FORMAT_R8G8_UINT;
        case GcnFormat::R8G8_SINT: return VK_FORMAT_R8G8_SINT;
        case GcnFormat::R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
        case GcnFormat::R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case GcnFormat::R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case GcnFormat::R32G32_UINT: return VK_FORMAT_R32G32_UINT;
        case GcnFormat::R32G32_SINT: return VK_FORMAT_R32G32_SINT;
        case GcnFormat::R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case GcnFormat::R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case GcnFormat::R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case GcnFormat::R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
        case GcnFormat::R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
        case GcnFormat::R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
        case GcnFormat::R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case GcnFormat::R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
        case GcnFormat::R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
        case GcnFormat::R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case GcnFormat::BC1_UNORM: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case GcnFormat::BC1_SRGB: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case GcnFormat::BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
        case GcnFormat::BC2_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
        case GcnFormat::BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
        case GcnFormat::BC3_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
        case GcnFormat::BC4_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
        case GcnFormat::BC4_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
        case GcnFormat::BC5_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
        case GcnFormat::BC5_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
        case GcnFormat::BC6H_UF16: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case GcnFormat::BC6H_SF16: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case GcnFormat::BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
        case GcnFormat::BC7_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
        default: return VK_FORMAT_UNDEFINED;
    }
}

GcnFormat ResourceManager::vulkanFormatToGcn(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8_UNORM: return GcnFormat::R8_UNORM;
        case VK_FORMAT_R8_SNORM: return GcnFormat::R8_SNORM;
        case VK_FORMAT_R8_UINT: return GcnFormat::R8_UINT;
        case VK_FORMAT_R8_SINT: return GcnFormat::R8_SINT;
        case VK_FORMAT_R16_UNORM: return GcnFormat::R16_UNORM;
        case VK_FORMAT_R16_SNORM: return GcnFormat::R16_SNORM;
        case VK_FORMAT_R16_SFLOAT: return GcnFormat::R16_FLOAT;
        case VK_FORMAT_R32_UINT: return GcnFormat::R32_UINT;
        case VK_FORMAT_R32_SINT: return GcnFormat::R32_SINT;
        case VK_FORMAT_R32_SFLOAT: return GcnFormat::R32_FLOAT;
        case VK_FORMAT_R8G8_UNORM: return GcnFormat::R8G8_UNORM;
        case VK_FORMAT_R8G8_SNORM: return GcnFormat::R8G8_SNORM;
        case VK_FORMAT_R8G8_UINT: return GcnFormat::R8G8_UINT;
        case VK_FORMAT_R8G8_SINT: return GcnFormat::R8G8_SINT;
        case VK_FORMAT_R16G16_UNORM: return GcnFormat::R16G16_UNORM;
        case VK_FORMAT_R16G16_SNORM: return GcnFormat::R16G16_SNORM;
        case VK_FORMAT_R16G16_SFLOAT: return GcnFormat::R16G16_FLOAT;
        case VK_FORMAT_R32G32_UINT: return GcnFormat::R32G32_UINT;
        case VK_FORMAT_R32G32_SINT: return GcnFormat::R32G32_SINT;
        case VK_FORMAT_R32G32_SFLOAT: return GcnFormat::R32G32_FLOAT;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return GcnFormat::R10G10B10A2_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return GcnFormat::R8G8B8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SNORM: return GcnFormat::R8G8B8A8_SNORM;
        case VK_FORMAT_R8G8B8A8_UINT: return GcnFormat::R8G8B8A8_UINT;
        case VK_FORMAT_R8G8B8A8_SINT: return GcnFormat::R8G8B8A8_SINT;
        case VK_FORMAT_R8G8B8A8_SRGB: return GcnFormat::R8G8B8A8_SRGB;
        case VK_FORMAT_R32G32B32A32_UINT: return GcnFormat::R32G32B32A32_UINT;
        case VK_FORMAT_R32G32B32A32_SINT: return GcnFormat::R32G32B32A32_SINT;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return GcnFormat::R32G32B32A32_FLOAT;
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return GcnFormat::BC1_UNORM;
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return GcnFormat::BC1_SRGB;
        case VK_FORMAT_BC2_UNORM_BLOCK: return GcnFormat::BC2_UNORM;
        case VK_FORMAT_BC2_SRGB_BLOCK: return GcnFormat::BC2_SRGB;
        case VK_FORMAT_BC3_UNORM_BLOCK: return GcnFormat::BC3_UNORM;
        case VK_FORMAT_BC3_SRGB_BLOCK: return GcnFormat::BC3_SRGB;
        case VK_FORMAT_BC4_UNORM_BLOCK: return GcnFormat::BC4_UNORM;
        case VK_FORMAT_BC4_SNORM_BLOCK: return GcnFormat::BC4_SNORM;
        case VK_FORMAT_BC5_UNORM_BLOCK: return GcnFormat::BC5_UNORM;
        case VK_FORMAT_BC5_SNORM_BLOCK: return GcnFormat::BC5_SNORM;
        case VK_FORMAT_BC6H_UFLOAT_BLOCK: return GcnFormat::BC6H_UF16;
        case VK_FORMAT_BC6H_SFLOAT_BLOCK: return GcnFormat::BC6H_SF16;
        case VK_FORMAT_BC7_UNORM_BLOCK: return GcnFormat::BC7_UNORM;
        case VK_FORMAT_BC7_SRGB_BLOCK: return GcnFormat::BC7_SRGB;
        default: return GcnFormat::INVALID;
    }
}

VkImageTiling ResourceManager::gcnTilingToVulkan(GcnTiling tiling) {
    switch (tiling) {
        case GcnTiling::LINEAR_GENERAL:
        case GcnTiling::LINEAR_ALIGNED:
            return VK_IMAGE_TILING_LINEAR;
        case GcnTiling::TILED_1D:
        case GcnTiling::TILED_2D:
        case GcnTiling::TILED_3D:
        case GcnTiling::PRT_TILED_1D:
        case GcnTiling::PRT_TILED_2D:
        case GcnTiling::PRT_TILED_3D:
            return VK_IMAGE_TILING_OPTIMAL;
        default:
            return VK_IMAGE_TILING_OPTIMAL;
    }
}

void ResourceManager::clearFrameResources() {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    frame_counter_++;

    // Remove resources not used in the last N frames
    const uint64_t max_age = 3;
    for (auto it = buffers_.begin(); it != buffers_.end();) {
        if (frame_counter_ - it->second.last_frame_used > max_age) {
            renderer_->destroyBuffer(it->second.buffer);
            it = buffers_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = images_.begin(); it != images_.end();) {
        if (frame_counter_ - it->second.last_frame_used > max_age) {
            renderer_->destroyImage(it->second.image);
            it = images_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = samplers_.begin(); it != samplers_.end();) {
        if (frame_counter_ - it->second.last_frame_used > max_age) {
            vkDestroySampler(renderer_->config().device, it->second.sampler, nullptr);
            it = samplers_.erase(it);
        } else {
            ++it;
        }
    }
}

void ResourceManager::clearAllResources() {
    std::lock_guard<std::mutex> lock(cache_mutex_);

    for (auto& [addr, entry] : buffers_) {
        renderer_->destroyBuffer(entry.buffer);
    }
    buffers_.clear();

    for (auto& [addr, entry] : images_) {
        renderer_->destroyImage(entry.image);
    }
    images_.clear();

    for (auto& [addr, entry] : samplers_) {
        vkDestroySampler(renderer_->config().device, entry.sampler, nullptr);
    }
    samplers_.clear();
}

bool ResourceManager::parseBufferDescriptor(const GcnResourceDescriptor& desc,
                                            uint64_t& out_base, uint32_t& out_num_records,
                                            VkFormat& out_format, uint32_t& out_stride) {
    out_base = desc.base_address;
    out_num_records = desc.num_records;

    // DW3: format (lower 16 bits) and stride (upper 16 bits)
    out_format = gcnFormatToVulkan(static_cast<GcnFormat>(desc.format_and_stride & 0xFFFF));
    out_stride = desc.format_and_stride >> 16;

    if (out_format == VK_FORMAT_UNDEFINED) {
        // Default to R32_UINT for buffer
        out_format = VK_FORMAT_R32_UINT;
        out_stride = 4;
    }

    return true;
}

bool ResourceManager::parseImageDescriptor(const GcnResourceDescriptor& desc,
                                           uint64_t& out_base, uint32_t& out_width,
                                           uint32_t& out_height, uint32_t& out_depth,
                                           uint32_t& out_array_size, uint32_t& out_mip_levels,
                                           VkFormat& out_format, GcnTiling& out_tiling) {
    out_base = desc.base_address;
    out_width = desc.width;
    out_height = desc.height;
    out_depth = desc.array_size & 0xFFFF;
    out_array_size = (desc.array_size >> 16) & 0xFFFF;
    out_mip_levels = desc.dim_mip & 0xF;
    out_format = gcnFormatToVulkan(static_cast<GcnFormat>(desc.format_and_stride & 0xFFFF));
    out_tiling = static_cast<GcnTiling>((desc.format_and_stride >> 16) & 0xF);

    if (out_format == VK_FORMAT_UNDEFINED) {
        out_format = VK_FORMAT_R8G8B8A8_UNORM;
    }
    if (out_width == 0) out_width = 1;
    if (out_height == 0) out_height = 1;

    return true;
}

bool ResourceManager::parseSamplerDescriptor(const GcnSamplerDescriptor& desc,
                                             VkSamplerCreateInfo& out_info) {
    out_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    out_info.magFilter = (desc.filter_mode & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    out_info.minFilter = (desc.filter_mode & 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    out_info.mipmapMode = (desc.mip_filter & 1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;

    // Clamp modes
    static const VkSamplerAddressMode clamp_modes[] = {
        VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
    };
    out_info.addressModeU = clamp_modes[desc.clamp_x % 5];
    out_info.addressModeV = clamp_modes[desc.clamp_y % 5];
    out_info.addressModeW = clamp_modes[desc.clamp_z % 5];

    out_info.anisotropyEnable = desc.max_aniso > 1 ? VK_TRUE : VK_FALSE;
    out_info.maxAnisotropy = static_cast<float>(desc.max_aniso);
    out_info.minLod = static_cast<float>(desc.min_lod);
    out_info.maxLod = static_cast<float>(desc.max_lod);
    out_info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    out_info.unnormalizedCoordinates = VK_FALSE;
    out_info.compareEnable = VK_FALSE;
    out_info.compareOp = VK_COMPARE_OP_ALWAYS;

    return true;
}

} // namespace p2gpu
