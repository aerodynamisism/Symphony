/* Resource management: textures, buffers, samplers for the GPU module.
 *
 * This is a vendored derivative of shadPS4's video core resource management.
 * Original copyright and license headers from shadPS4 are preserved. */
#pragma once

#include "p2gpu.h"
#include "renderer.hpp"
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <string>
#include <mutex>

namespace p2gpu {

// GCN resource descriptor formats (from hardware docs)
enum class GcnFormat : uint32_t {
    INVALID = 0x00000000,
    // 8-bit
    R8_UNORM        = 0x00000000,
    R8_SNORM        = 0x00000001,
    R8_USCALED      = 0x00000002,
    R8_SSCALED      = 0x00000003,
    R8_UINT         = 0x00000004,
    R8_SINT         = 0x00000005,
    // 16-bit
    R16_UNORM       = 0x00000010,
    R16_SNORM       = 0x00000011,
    R16_USCALED     = 0x00000012,
    R16_SSCALED     = 0x00000013,
    R16_UINT        = 0x00000014,
    R16_SINT        = 0x00000015,
    R16_FLOAT       = 0x00000016,
    // 32-bit
    R32_UINT        = 0x00000020,
    R32_SINT        = 0x00000021,
    R32_FLOAT       = 0x00000022,
    // 8_8
    R8G8_UNORM      = 0x00000030,
    R8G8_SNORM      = 0x00000031,
    R8G8_USCALED    = 0x00000032,
    R8G8_SSCALED    = 0x00000033,
    R8G8_UINT       = 0x00000034,
    R8G8_SINT       = 0x00000035,
    // 16_16
    R16G16_UNORM    = 0x00000040,
    R16G16_SNORM    = 0x00000041,
    R16G16_USCALED  = 0x00000042,
    R16G16_SSCALED  = 0x00000043,
    R16G16_UINT     = 0x00000044,
    R16G16_SINT     = 0x00000045,
    R16G16_FLOAT    = 0x00000046,
    // 32_32
    R32G32_UINT     = 0x00000050,
    R32G32_SINT     = 0x00000051,
    R32G32_FLOAT    = 0x00000052,
    // 10_10_10_2
    R10G10B10A2_UNORM = 0x00000060,
    R10G10B10A2_UINT  = 0x00000061,
    // 8_8_8_8
    R8G8B8A8_UNORM  = 0x00000070,
    R8G8B8A8_SNORM  = 0x00000071,
    R8G8B8A8_USCALED= 0x00000072,
    R8G8B8A8_SSCALED= 0x00000073,
    R8G8B8A8_UINT   = 0x00000074,
    R8G8B8A8_SINT   = 0x00000075,
    R8G8B8A8_SRGB   = 0x00000076,
    // 32_32_32_32
    R32G32B32A32_UINT = 0x00000080,
    R32G32B32A32_SINT = 0x00000081,
    R32G32B32A32_FLOAT= 0x00000082,
    // BC compressed
    BC1_UNORM       = 0x00000100,
    BC1_SRGB        = 0x00000101,
    BC2_UNORM       = 0x00000110,
    BC2_SRGB        = 0x00000111,
    BC3_UNORM       = 0x00000120,
    BC3_SRGB        = 0x00000121,
    BC4_UNORM       = 0x00000130,
    BC4_SNORM       = 0x00000131,
    BC5_UNORM       = 0x00000140,
    BC5_SNORM       = 0x00000141,
    BC6H_UF16       = 0x00000150,
    BC6H_SF16       = 0x00000151,
    BC7_UNORM       = 0x00000160,
    BC7_SRGB        = 0x00000161,
};

// Tiling modes (from GCN GB_TILE_MODE)
enum class GcnTiling : uint32_t {
    LINEAR_GENERAL      = 0,
    LINEAR_ALIGNED      = 1,
    TILED_1D            = 2,
    TILED_2D            = 3,
    TILED_3D            = 4,
    PRT_TILED_1D        = 5,
    PRT_TILED_2D        = 6,
    PRT_TILED_3D        = 7,
    MAX_TILING_MODES    = 8,
};

// Resource descriptor (as written by the guest in command buffers)
struct GcnResourceDescriptor {
    // DW0-DW1: Base address (64-bit)
    uint64_t base_address = 0;

    // DW2: Num records / width/height/depth
    union {
        uint32_t num_records;
        struct {
            uint16_t width;
            uint16_t height;
        };
    };

    // DW3: Format and stride
    uint32_t format_and_stride = 0;

    // DW4-DW5: For images - more dimensions, mip info
    uint32_t dim_mip = 0;
    uint32_t array_size = 0;

    // DW6-DW7: For buffers - stride, etc.
    uint32_t stride = 0;
    uint32_t reserved = 0;
};

// Sampler descriptor
struct GcnSamplerDescriptor {
    uint32_t clamp_x = 0;
    uint32_t clamp_y = 0;
    uint32_t clamp_z = 0;
    uint32_t max_aniso = 0;
    uint32_t min_lod = 0;
    uint32_t max_lod = 0;
    uint32_t border_color = 0;
    uint32_t filter_mode = 0;
    uint32_t mip_filter = 0;
    uint32_t perf_mip = 0;
    uint32_t perf_z = 0;
    uint32_t reserved[4] = {};
};

// Resource manager
class ResourceManager {
public:
    ResourceManager(Renderer* renderer);
    ~ResourceManager();

    // Initialize with renderer
    bool initialize(Renderer* renderer);

    // Create/update resources from guest descriptors
    VulkanBuffer createBufferResource(const GcnResourceDescriptor& desc,
                                      const uint8_t* guest_memory);
    VulkanImage createImageResource(const GcnResourceDescriptor& desc,
                                    const uint8_t* guest_memory);
    VulkanImage createImageResource(const GcnResourceDescriptor& desc,
                                    VkFormat format,
                                    uint32_t width, uint32_t height,
                                    uint32_t depth, uint32_t array_size,
                                    uint32_t mip_levels,
                                    const uint8_t* guest_memory);

    // Sampler creation
    VkSampler createSampler(const GcnSamplerDescriptor& desc);

    // Get or create resources (cached by GPU address)
    VulkanBuffer* getOrCreateBuffer(uint64_t gpu_addr, const GcnResourceDescriptor& desc,
                                    const uint8_t* guest_memory);
    VulkanImage* getOrCreateImage(uint64_t gpu_addr, const GcnResourceDescriptor& desc,
                                  const uint8_t* guest_memory);
    VkSampler getOrCreateSampler(uint64_t gpu_addr, const GcnSamplerDescriptor& desc);

    // Update resource data from guest memory
    void updateBufferFromGuest(VulkanBuffer* buffer, const uint8_t* guest_memory,
                               uint64_t gpu_addr, size_t size);
    void updateImageFromGuest(VulkanImage* image, const uint8_t* guest_memory,
                              uint64_t gpu_addr);

    // Resource lookup by GPU address
    VulkanBuffer* findBuffer(uint64_t gpu_addr);
    VulkanImage* findImage(uint64_t gpu_addr);
    VkSampler findSampler(uint64_t gpu_addr);

    // Format conversion
    static VkFormat gcnFormatToVulkan(GcnFormat format);
    static GcnFormat vulkanFormatToGcn(VkFormat format);

    // Tiling conversion
    static VkImageTiling gcnTilingToVulkan(GcnTiling tiling);

    // Clear caches (for frame boundaries)
    void clearFrameResources();
    void clearAllResources();

    // Statistics
    size_t getBufferCount() const { return buffers_.size(); }
    size_t getImageCount() const { return images_.size(); }
    size_t getSamplerCount() const { return samplers_.size(); }

private:
    Renderer* renderer_ = nullptr;

    // Resource caches (keyed by GPU address)
    struct BufferEntry {
        VulkanBuffer buffer;
        uint64_t gpu_addr = 0;
        uint64_t last_frame_used = 0;
    };
    struct ImageEntry {
        VulkanImage image;
        uint64_t gpu_addr = 0;
        uint64_t last_frame_used = 0;
    };
    struct SamplerEntry {
        VkSampler sampler = VK_NULL_HANDLE;
        uint64_t gpu_addr = 0;
        uint64_t last_frame_used = 0;
    };

    std::unordered_map<uint64_t, BufferEntry> buffers_;
    std::unordered_map<uint64_t, ImageEntry> images_;
    std::unordered_map<uint64_t, SamplerEntry> samplers_;
    std::mutex cache_mutex_;

    uint64_t frame_counter_ = 0;

    // GCN descriptor parsing
    bool parseBufferDescriptor(const GcnResourceDescriptor& desc,
                               uint64_t& out_base, uint32_t& out_num_records,
                               VkFormat& out_format, uint32_t& out_stride);
    bool parseImageDescriptor(const GcnResourceDescriptor& desc,
                              uint64_t& out_base, uint32_t& out_width,
                              uint32_t& out_height, uint32_t& out_depth,
                              uint32_t& out_array_size, uint32_t& out_mip_levels,
                              VkFormat& out_format, GcnTiling& out_tiling);
    bool parseSamplerDescriptor(const GcnSamplerDescriptor& desc,
                                VkSamplerCreateInfo& out_info);
};

} // namespace p2gpu
