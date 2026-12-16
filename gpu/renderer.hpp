/* Vulkan renderer: records and submits Vulkan command buffers for the
 * translated draws.
 *
 * This is a vendored derivative of shadPS4's video core renderer.
 * Original copyright and license headers from shadPS4 are preserved. */
#pragma once

#include "p2gpu.h"
#include "command_processor.hpp"
#include "guest_texture.hpp"
#include <vulkan/vulkan.h>
#include <vector>
#include <unordered_map>
#include <array>
#include <memory>
#include <mutex>
#include <set>

/* Per-draw uniform block size: 16 user dwords plus 48 resolved scalar-load slots. */
static constexpr uint32_t kTranslatedConstantDwords = 64u;
/* Texture slots: binding 1 is slot 0, then bindings 3, 4 and 5 are slots 1..3. */
static constexpr uint32_t kTranslatedImageSlots = 4u;

namespace p2gpu {

// Vulkan resource handles
struct VulkanBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkBufferUsageFlags usage = 0;
    VkMemoryPropertyFlags properties = 0;
    void* mapped = nullptr;
};

struct VulkanImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent = {1, 1, 1};
    uint32_t mip_levels = 1;
    uint32_t array_layers = 1;
    VkImageUsageFlags usage = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct VulkanPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout desc_set_layout = VK_NULL_HANDLE;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
};

// Pipeline key for caching
struct PipelineKey {
    // Shader hashes
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;

    // Render target state
    VkFormat rt_format = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t rt_count = 1;

    // Primitive topology
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    // Vertex input
    struct VertexBinding {
        uint32_t binding = 0;
        uint32_t stride = 0;
        VkVertexInputRate input_rate = VK_VERTEX_INPUT_RATE_VERTEX;
    };
    std::array<VertexBinding, 4> vertex_bindings{};
    uint32_t vertex_binding_count = 0;

    struct VertexAttribute {
        uint32_t location = 0;
        uint32_t binding = 0;
        VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
        uint32_t offset = 0;
    };
    std::array<VertexAttribute, 8> vertex_attributes{};
    uint32_t vertex_attribute_count = 0;

    // Viewport/scissor dynamic state
    bool dynamic_viewport = true;
    bool dynamic_scissor = true;

    // Guest CB_BLEND0_CONTROL word: enable and the color/alpha factors and ops.
    uint32_t blend_control = 0;

    bool operator==(const PipelineKey& other) const;
    bool operator!=(const PipelineKey& other) const { return !(*this == other); }
};

// Hash for PipelineKey
struct PipelineKeyHash {
    size_t operator()(const PipelineKey& key) const;
};

// Resource binding info
struct ResourceBindingInfo {
    // For buffer resources
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize range = VK_WHOLE_SIZE;

    // For image resources
    VkImageView image_view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkImageLayout image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // Descriptor type
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
};

// Renderer configuration
struct RendererConfig {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue graphics_queue = VK_NULL_HANDLE;
    VkQueue present_queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = 0;
    uint32_t present_queue_family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchain_format = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR swapchain_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D swapchain_extent = {1920, 1080};
    std::vector<VkImage> swapchain_images;
    std::vector<VkImageView> swapchain_image_views;
    std::vector<VkFramebuffer> swapchain_framebuffers;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> command_buffers;
    std::vector<VkSemaphore> image_available_semaphores;
    std::vector<VkSemaphore> render_finished_semaphores;
    std::vector<VkFence> in_flight_fences;
    size_t current_frame = 0;
    uint32_t max_frames_in_flight = 2;
    bool validation_enabled = false;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
};

// Renderer statistics
struct RendererStats {
    uint64_t frames_rendered = 0;
    uint64_t draws_submitted = 0;
    uint64_t pipelines_created = 0;
    uint64_t descriptor_sets_updated = 0;
    uint64_t memory_allocated_bytes = 0;
    uint64_t named_target_draws = 0;
    uint64_t target_sampled_draws = 0;
    uint64_t blended_draws = 0;
    double gpu_time_ms = 0.0;
    /* Timing of the translated draw path in milliseconds (flip cost probe). */
    uint64_t translated_draws_timed = 0;
    double draw_wait_ms = 0.0;
    double draw_record_ms = 0.0;
    double draw_submit_ms = 0.0;
    double draw_fence_ms = 0.0;
};

class Renderer {
public:
    Renderer();
    ~Renderer();

    // Initialize the renderer
    bool initialize(const RendererConfig& config, char* err, size_t err_len);

    // Cleanup
    void shutdown();

    // Configuration the renderer was initialized with.
    const RendererConfig& config() const { return config_; }

    // Submit a command buffer (decoded from guest PM4)
    // Returns true if the frame should be presented
    bool submitCommandBuffer(const CommandProcessorState& cp_state,
                             const uint8_t* guest_memory, size_t guest_memory_size);

    // Present the current frame
    VkResult present();

    // Get statistics
    const RendererStats& getStats() const { return stats_; }

    /* Takes and resets the translated draw timing counters. */
    void takeDrawProfile(unsigned long* draws, double* wait_ms, double* record_ms,
                         double* submit_ms, double* fence_ms);

    /* One vertex as the bootstrap pipeline reads it: NDC position, RGBA colour, UV. */
    struct Vertex {
        float position[4];
        float colour[4];
        float uv[2];
    };

    /* The target a draw renders into. Headless sets the offscreen framebuffer here; with no
     * target set the draw uses the swapchain framebuffer of the current frame. */
    void setHeadlessTarget(VkFramebuffer framebuffer) { target_fb_ = framebuffer; }

    /* Records and submits one indexed draw into the target: clear, viewport, pipeline, vertex
     * and index buffers, vkCmdDrawIndexed. Runs on the bootstrap shaders until the GCN
     * translator replaces them (B71). */
    bool drawIndexed(const Vertex* vertices, uint32_t vertex_count,
                     const uint16_t* indices, uint32_t index_count,
                     char* err, size_t err_len);

    /* Binds an RGBA8 texture for the fragment sampler (set 0, binding 1): this is what the
     * command processor's SET_RESOURCES fills. Until one is bound, draws sample a 1x1 white
     * image, so the output is the vertex colour alone. */
    bool bindTexture(const void* rgba, uint32_t width, uint32_t height,
                     char* err, size_t err_len,
                     const GuestSamplerDescriptor* sampler = nullptr);
    /* Same, for a surface whose Vulkan format and byte count are not RGBA8 (for example a
     * BC3 guest atlas).  bytes is the exact upload size. */
    bool bindTextureFormat(const void* data, size_t bytes, uint32_t width, uint32_t height,
                           VkFormat format, char* err, size_t err_len,
                           const GuestSamplerDescriptor* sampler = nullptr);
    /* Guest texture cache: binds an image the guest stream keyed by `key` (descriptors plus a
     * content hash). A repeated key reuses the uploaded image and only re-latches the descriptor
     * set, so alternating between a rendered target and a guest atlas no longer re-uploads the
     * atlas on every draw. The cache is bounded; the least recently used entry is destroyed. */
    bool bindCachedTexture(uint64_t key, const void* data, size_t bytes, uint32_t width,
                           uint32_t height, VkFormat format, char* err, size_t err_len,
                           const GuestSamplerDescriptor* sampler = nullptr,
                           uint32_t texture_slot = 0);

    /* Named colour targets: a translated draw whose guest CB_COLOR0_BASE is non-zero renders
     * into a persistent image keyed by that address (value << 8) instead of the single
     * headless target.  A T# whose base names one of these targets samples the rendered
     * image rather than detiling guest memory. */
    bool hasRenderTarget(uint64_t gpu_addr) const;
    bool bindTargetTexture(uint64_t gpu_addr, const GuestSamplerDescriptor* sampler,
                           char* err, size_t err_len, uint32_t texture_slot = 0);
    uint64_t boundTargetTexture() const { return bound_target_addr_; }

    struct RenderTargetInfo {
        VkImage image = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0;
        uint32_t height = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint64_t gpu_addr = 0;
    };
    /* Extent and image of the named target at `gpu_addr` (key CB_COLOR0_BASE << 8). */
    bool renderTargetInfo(uint64_t gpu_addr, RenderTargetInfo& out) const;
    /* Copies the last named target a translated draw rendered into. */
    bool lastRenderTarget(RenderTargetInfo& out) const;
    void setRenderTargetLayout(uint64_t gpu_addr, VkImageLayout layout);
    /* Diagnostic: print the last translated draws (target, sampled target, blend, primitive). */
    void dumpRecentDraws() const;

    /* A draw driven by translated guest shader programs.  The vertex layout is decoded from
     * the V# descriptors in the submitted stream; the vertex streams are the guest's own
     * bytes.  The pipeline is built from the two SPIR-V modules (already validated by the
     * caller) and cached by shader hash and layout. */
    struct TranslatedVertexStream {
        const void* data = nullptr;
        size_t bytes = 0;
    };
    struct TranslatedDraw {
        const std::vector<uint32_t>* vs = nullptr;
        const std::vector<uint32_t>* ps = nullptr;
        std::array<VkVertexInputBindingDescription, 4> bindings{};
        uint32_t binding_count = 0;
        std::array<VkVertexInputAttributeDescription, 8> attributes{};
        uint32_t attribute_count = 0;
        std::array<TranslatedVertexStream, 4> streams{};
        uint32_t stream_count = 0;
        /* The guest user-constant block for this draw (set 0, binding 0).  The cached
         * vertex module reads it; values do not select a module. */
        std::array<uint32_t, kTranslatedConstantDwords> constants{};
        uint32_t constant_count = 0;
        /* Pixel user data s0..s15 (SH 0x0c..0x1b) plus scalar-load slots, set 0 binding 2. */
        std::array<uint32_t, kTranslatedConstantDwords> ps_constants{};
        uint32_t ps_constant_count = 0;
        const uint16_t* indices = nullptr;
        uint32_t index_count = 0;
        /* Guest VGT_PRIMITIVE_TYPE (uconfig 0x242).  The translated pipeline must use the
         * guest's topology: a four-index triangle strip on a triangle-list pipeline draws
         * only its first triangle. */
        uint32_t primitive_type = 6;
        /* Guest CB_COLOR0_BASE (context 0x318) as the GPU byte address it names (value << 8).
         * Zero keeps the single headless/swapchain target of the bootstrap path. */
        uint64_t target_gpu_addr = 0;
        /* Logical extent of the named target from the guest's CB setup NOP hint
         * (0,0 keeps the swapchain extent).  Named targets are tile-padded in the
         * CB pitch/slice registers, so their sampled T# extent is smaller. */
        uint32_t target_width = 0;
        uint32_t target_height = 0;
        /* Guest CB_BLEND0_CONTROL word (enable bit 30 plus factors/ops). */
        uint32_t blend_control = 0;
        /* Guest PA_CL_VPORT_* when the stream wrote a sane 1920x1080 viewport. */
        bool guest_viewport = false;
        float viewport_xscale = 0.0f;
        float viewport_xoffset = 0.0f;
        float viewport_yscale = 0.0f;
        float viewport_yoffset = 0.0f;
        /* Named targets the pixel stage samples this draw: their layouts move to
         * SHADER_READ_ONLY; a draw that samples its own target is refused. */
        uint64_t sampled_target_addr = 0;
        std::array<uint64_t, kTranslatedImageSlots> sampled_target_addrs{};
        uint32_t sampled_target_count = 0;
    };
    bool drawTranslated(const TranslatedDraw& draw, char* err, size_t err_len);

    // Resource management
    VulkanBuffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                              VkMemoryPropertyFlags properties);
    void destroyBuffer(VulkanBuffer& buffer);
    void updateBuffer(VulkanBuffer& buffer, const void* data, VkDeviceSize size,
                      VkDeviceSize offset = 0);

    VulkanImage createImage(uint32_t width, uint32_t height, VkFormat format,
                            VkImageUsageFlags usage, VkMemoryPropertyFlags properties,
                            uint32_t mip_levels = 1, uint32_t array_layers = 1);
    VulkanImage createImageFromGuestMemory(uint64_t gpu_addr, uint32_t width,
                                           uint32_t height, VkFormat format,
                                           const uint8_t* guest_memory);
    void destroyImage(VulkanImage& image);
    void updateImageFromGuest(VulkanImage& image, const uint8_t* guest_memory,
                              uint64_t gpu_addr, size_t bytes = 0);

    // Pipeline management
    VulkanPipeline getOrCreatePipeline(const PipelineKey& key);

    // Descriptor management
    void updateDescriptorSet(VulkanPipeline& pipeline,
                             const std::vector<ResourceBindingInfo>& bindings);

    // Guest memory access
    const uint8_t* mapGuestMemory(uint64_t gpu_addr, size_t size);
    void unmapGuestMemory();

private:
    RendererConfig config_;
    RendererStats stats_;

    // Descriptor set state shared by every pipeline.
    VkDescriptorSetLayout desc_set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> desc_sets_;

    // Pipeline cache
    std::unordered_map<PipelineKey, VulkanPipeline, PipelineKeyHash> pipeline_cache_;

    // Resource tracking
    std::vector<VulkanBuffer> buffers_;
    std::vector<VulkanImage> images_;
    std::mutex resource_mutex_;

    // Guest memory mapping (for direct GPU address access)
    struct GuestMapping {
        uint64_t gpu_base = 0;
        const uint8_t* host_ptr = nullptr;
        size_t size = 0;
    };
    std::vector<GuestMapping> guest_mappings_;

    // Shader module cache
    struct ShaderModule {
        VkShaderModule module = VK_NULL_HANDLE;
        uint64_t hash = 0;
        ShaderStage stage;
    };
    std::unordered_map<uint64_t, ShaderModule> shader_cache_;

    // Frame synchronization
    std::vector<VkFence> frame_fences_;
    size_t frame_index_ = 0;

    // The bootstrap draw's target, pipeline and stream buffers, created on first use.
    VkFramebuffer target_fb_ = VK_NULL_HANDLE;
    VulkanPipeline draw_pipeline_;
    bool have_draw_pipeline_ = false;
    VulkanBuffer vbuf_;
    VulkanBuffer ibuf_;
    VulkanImage white_image_;
    VulkanImage bound_image_;
    /* Bounded cache of guest texture images, keyed by descriptor + content hash. */
    struct CachedTexture {
        VulkanImage image;
        uint64_t last_use = 0;
        size_t bytes = 0;
    };
    std::unordered_map<uint64_t, CachedTexture> cached_textures_;
    uint64_t texture_use_clock_ = 0;
    /* Guest S# samplers created for the translated sampler path, cached by descriptor
     * fields so repeated binds do not create a sampler per draw. */
    std::unordered_map<uint64_t, VkSampler> guest_sampler_cache_;
    VkSampler getOrCreateGuestSampler(const GuestSamplerDescriptor& s);

    /* Persistent colour targets routed by guest CB_COLOR0_BASE.  Images are owned by
     * images_ (createImage tracks them); the map owns only the framebuffer copy. */
    struct RenderTarget {
        VulkanImage image;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        bool cleared = false;
    };
    std::unordered_map<uint64_t, RenderTarget> render_targets_;
    struct DrawSummary {
        uint64_t target = 0;
        uint64_t sampled = 0;
        uint32_t primitive = 0;
        uint32_t index_count = 0;
        bool blend = false;
        bool guest_viewport = false;
    };
    std::array<DrawSummary, 48> recent_draws_{};
    size_t recent_draw_count_ = 0;
    size_t recent_draw_next_ = 0;
    uint64_t last_target_addr_ = 0;
    uint64_t bound_target_addr_ = 0;
    VkRenderPass target_render_pass_ = VK_NULL_HANDLE;

    /* Translated-shader draws: one cached pipeline per shader/layout key and one set of host
     * vertex/uniform buffers per frame-in-flight slot, so recording slot N+1 does not
     * overwrite buffers still read by the draw submitted from slot N. */
    std::unordered_map<uint64_t, VulkanPipeline> translated_pipelines_;
    std::vector<std::array<VulkanBuffer, 4>> translated_vbufs_;
    std::vector<VulkanBuffer> translated_ibufs_;
    std::vector<VulkanBuffer> translated_ubos_;
    std::vector<VulkanBuffer> translated_ps_ubos_;
    std::array<VkImageView, kTranslatedImageSlots> pending_tex_view_{};
    std::array<VkSampler, kTranslatedImageSlots> pending_tex_sampler_{};
    std::vector<std::array<VkImageView, kTranslatedImageSlots>> slot_tex_views_;
    std::vector<std::array<VkSampler, kTranslatedImageSlots>> slot_tex_samplers_;
    /* Whether the slot's fence has a submission that has not been waited for yet. */
    std::vector<uint8_t> fence_in_use_;

    void queueTextureBinding(VkImageView view, VkSampler sampler, uint32_t texture_slot = 0);
    void applyTextureBinding(VkDescriptorSet set, VkImageView view, VkSampler sampler,
                             uint32_t texture_slot = 0);
    void ensureSlotTexture(size_t frame);
    void waitAllDrawSlots();
    void applyPendingTextureAll();
    void writeConstantBinding();

    // Vulkan helpers
    VkShaderModule createShaderModule(const std::vector<uint32_t>& spirv);
    VkPipelineLayout createPipelineLayout(VkDescriptorSetLayout desc_set_layout);
    VkDescriptorSetLayout createDescriptorSetLayout();
    VkDescriptorPool createDescriptorPool();
    VkDescriptorSet allocateDescriptorSet(VkDescriptorPool pool,
                                          VkDescriptorSetLayout layout);
    VkRenderPass createRenderPass(VkFormat format);
    VkRenderPass createTargetRenderPass(VkFormat format);
    VkFramebuffer createFramebuffer(VkImageView view, VkExtent2D extent);
    void recordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                            VkImageLayout new_layout);
    VkCommandBuffer beginSingleTimeCommands();
    void endSingleTimeCommands(VkCommandBuffer cmd);
    void transitionImageLayout(VkImage image, VkFormat format,
                               VkImageLayout old_layout, VkImageLayout new_layout);
    void copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t width,
                           uint32_t height);
    uint32_t findMemoryType(uint32_t type_filter,
                            VkMemoryPropertyFlags properties);
    VkFormat findSupportedFormat(const std::vector<VkFormat>& candidates,
                                 VkImageTiling tiling,
                                 VkFormatFeatureFlags features);

    // Pipeline creation
    VulkanPipeline createPipeline(const PipelineKey& key);
    VulkanPipeline createGraphicsPipeline(const PipelineKey& key,
                                          const std::vector<uint32_t>& vs_spirv,
                                          const std::vector<uint32_t>& ps_spirv);

    // Draw execution
    void recordDrawCommands(VkCommandBuffer cmd,
                            const CommandProcessorState& cp_state,
                            const PipelineKey& pipeline_key);

    // Resource binding
    void bindVertexBuffers(VkCommandBuffer cmd, const PipelineState& pipeline);
    void bindDescriptorSets(VkCommandBuffer cmd, const VulkanPipeline& pipeline,
                            const PipelineState& pipe_state);
    void bindIndexBuffer(VkCommandBuffer cmd, const PipelineState& pipeline);
};

} // namespace p2gpu
