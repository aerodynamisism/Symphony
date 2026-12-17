/* Vulkan renderer implementation */
#include "renderer.hpp"
#include "blend_state.hpp"
#include "bootstrap_shaders.hpp"
#include "command_processor.hpp"
#include "resources.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <set>
#include <chrono>

namespace p2gpu {

static VkBlendFactor vkBlendFactor(BlendFactor f) {
    switch (f) {
    case BlendFactor::Zero: return VK_BLEND_FACTOR_ZERO;
    case BlendFactor::One: return VK_BLEND_FACTOR_ONE;
    case BlendFactor::SrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
    case BlendFactor::OneMinusSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case BlendFactor::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case BlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case BlendFactor::DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
    case BlendFactor::OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case BlendFactor::DstColor: return VK_BLEND_FACTOR_DST_COLOR;
    case BlendFactor::OneMinusDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case BlendFactor::SrcAlphaSaturate: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case BlendFactor::ConstantColor: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case BlendFactor::OneMinusConstantColor: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case BlendFactor::Src1Color: return VK_BLEND_FACTOR_SRC1_COLOR;
    case BlendFactor::InvSrc1Color: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case BlendFactor::Src1Alpha: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case BlendFactor::InvSrc1Alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case BlendFactor::ConstantAlpha: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case BlendFactor::OneMinusConstantAlpha: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ZERO;
}

static VkBlendOp vkBlendOp(BlendOp op) {
    switch (op) {
    case BlendOp::Add: return VK_BLEND_OP_ADD;
    case BlendOp::Subtract: return VK_BLEND_OP_SUBTRACT;
    case BlendOp::Min: return VK_BLEND_OP_MIN;
    case BlendOp::Max: return VK_BLEND_OP_MAX;
    case BlendOp::ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    }
    return VK_BLEND_OP_ADD;
}

static double draw_now_ms() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

Renderer::Renderer() = default;
Renderer::~Renderer() {
    shutdown();
}

bool Renderer::initialize(const RendererConfig& config, char*, size_t) {
    config_ = config;

    // Create descriptor set layout: binding 0 is the vertex user-constant UBO, binding 1 the
    // first fragment texture sampler, binding 2 the pixel user-constant UBO, and bindings
    // 3..5 the extra fragment texture samplers (a pixel program may sample up to four
    // different T# windows; SHADER logo/transition programs sample three).
    VkDescriptorSetLayoutBinding bindings[2 + kTranslatedImageSlots] = {};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    for (uint32_t s = 1; s < kTranslatedImageSlots; s++) {
        const uint32_t b = 2u + s; // 3, 4, 5
        bindings[2 + s].binding = b;
        bindings[2 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[2 + s].descriptorCount = 1;
        bindings[2 + s].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }

    VkDescriptorSetLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layout_info.bindingCount = 2 + kTranslatedImageSlots;
    layout_info.pBindings = bindings;

    VkResult result = vkCreateDescriptorSetLayout(config_.device, &layout_info, nullptr,
                                                  &desc_set_layout_);
    if (result != VK_SUCCESS) {
        return false;
    }

    // Create descriptor pool
    VkDescriptorPoolSize pool_sizes[2] = {};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    pool_sizes[0].descriptorCount = config_.max_frames_in_flight * 2u;
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[1].descriptorCount = config_.max_frames_in_flight * kTranslatedImageSlots;

    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = pool_sizes;
    pool_info.maxSets = config_.max_frames_in_flight;

    result = vkCreateDescriptorPool(config_.device, &pool_info, nullptr,
                                    &desc_pool_);
    if (result != VK_SUCCESS) {
        return false;
    }

    // Allocate descriptor sets
    desc_sets_.resize(config_.max_frames_in_flight);
    std::vector<VkDescriptorSetLayout> layouts(config_.max_frames_in_flight, desc_set_layout_);
    VkDescriptorSetAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc_info.descriptorPool = desc_pool_;
    alloc_info.descriptorSetCount = config_.max_frames_in_flight;
    alloc_info.pSetLayouts = layouts.data();

    result = vkAllocateDescriptorSets(config_.device, &alloc_info, desc_sets_.data());
    if (result != VK_SUCCESS) {
        return false;
    }

    /* One host-visible user-constant block per frame-in-flight slot, refilled for each
     * translated draw recorded in that slot.  The block is kTranslatedConstantDwords dwords
     * (256 bytes): 16 user dwords plus the resolved pixel scalar-load slots. */
    translated_vbufs_.resize(config_.max_frames_in_flight);
    translated_ibufs_.resize(config_.max_frames_in_flight);
    translated_ubos_.resize(config_.max_frames_in_flight);
    translated_ps_ubos_.resize(config_.max_frames_in_flight);
    slot_tex_views_.resize(config_.max_frames_in_flight);
    slot_tex_samplers_.resize(config_.max_frames_in_flight);
    for (size_t i = 0; i < config_.max_frames_in_flight; i++) {
        slot_tex_views_[i].fill(VK_NULL_HANDLE);
        slot_tex_samplers_[i].fill(VK_NULL_HANDLE);
        translated_ubos_[i] = createBuffer(kTranslatedConstantDwords * 4u,
                                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        translated_ps_ubos_[i] = createBuffer(kTranslatedConstantDwords * 4u,
                                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!translated_ubos_[i].buffer || !translated_ubos_[i].mapped ||
            !translated_ps_ubos_[i].buffer || !translated_ps_ubos_[i].mapped)
            return false;
    }
    fence_in_use_.assign(config_.max_frames_in_flight, 0);
    writeConstantBinding();

    /* Default texture: 1x1 white, so an unbound draw writes its vertex colour unchanged. */
    {
        const uint8_t white[4] = {255, 255, 255, 255};
        white_image_ = createImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!white_image_.image || !white_image_.view || !white_image_.sampler)
            return false;
        updateImageFromGuest(white_image_, white, 0);
        for (uint32_t s = 0; s < kTranslatedImageSlots; s++)
            queueTextureBinding(white_image_.view, white_image_.sampler, s);
    }

    // Create render pass if not provided
    if (!config_.render_pass) {
        config_.render_pass = createRenderPass(config_.swapchain_format);
    }

    // Create framebuffers for swapchain images
    if (!config_.swapchain_framebuffers.empty()) {
        // Already created
    } else if (config_.swapchain && !config_.swapchain_image_views.empty()) {
        config_.swapchain_framebuffers.resize(config_.swapchain_image_views.size());
        for (size_t i = 0; i < config_.swapchain_image_views.size(); i++) {
            config_.swapchain_framebuffers[i] = createFramebuffer(
                config_.swapchain_image_views[i], config_.swapchain_extent);
        }
    }

    return true;
}

void Renderer::shutdown() {
    fprintf(stderr,
            "[gpu] resource summary: pipelines_created=%llu pipelines_cached=%zu render_targets=%zu "
            "images=%zu buffers=%zu cached_textures=%zu guest_samplers=%zu memory_allocated=%llu\n",
            (unsigned long long)stats_.pipelines_created, translated_pipelines_.size(),
            render_targets_.size(), images_.size(), buffers_.size(), cached_textures_.size(),
            guest_sampler_cache_.size(), (unsigned long long)stats_.memory_allocated_bytes);

    if (!config_.device) return;

    vkDeviceWaitIdle(config_.device);

    // Destroy pipelines
    for (auto& [key, pipeline] : pipeline_cache_) {
        if (pipeline.pipeline) vkDestroyPipeline(config_.device, pipeline.pipeline, nullptr);
        if (pipeline.layout) vkDestroyPipelineLayout(config_.device, pipeline.layout, nullptr);
        if (pipeline.desc_set_layout) vkDestroyDescriptorSetLayout(config_.device, pipeline.desc_set_layout, nullptr);
        if (pipeline.desc_pool) vkDestroyDescriptorPool(config_.device, pipeline.desc_pool, nullptr);
    }
    pipeline_cache_.clear();

    // Destroy descriptor pool
    if (desc_pool_) {
        vkDestroyDescriptorPool(config_.device, desc_pool_, nullptr);
        desc_pool_ = VK_NULL_HANDLE;
    }

    // Destroy descriptor set layout
    if (desc_set_layout_) {
        vkDestroyDescriptorSetLayout(config_.device, desc_set_layout_, nullptr);
        desc_set_layout_ = VK_NULL_HANDLE;
    }

    /* Destroy the translated-draw buffers first: destroyBuffer removes each from buffers_, so
     * the general loop below cannot free the same VkBuffer/VkDeviceMemory twice. */
    for (auto& slot_bufs : translated_vbufs_)
        for (auto& buffer : slot_bufs)
            destroyBuffer(buffer);
    for (auto& buffer : translated_ibufs_)
        destroyBuffer(buffer);
    for (auto& buffer : translated_ubos_)
        destroyBuffer(buffer);
    for (auto& buffer : translated_ps_ubos_)
        destroyBuffer(buffer);
    translated_vbufs_.clear();
    translated_ibufs_.clear();
    translated_ubos_.clear();
    translated_ps_ubos_.clear();

    // Destroy resources
    for (auto& buffer : buffers_) {
        if (buffer.buffer) vkDestroyBuffer(config_.device, buffer.buffer, nullptr);
        if (buffer.memory) vkFreeMemory(config_.device, buffer.memory, nullptr);
    }
    buffers_.clear();

    /* Named render targets own a framebuffer over an image in images_; clear the map before
     * the image loop destroys the images themselves. */
    for (auto& [addr, target] : render_targets_) {
        if (target.framebuffer) vkDestroyFramebuffer(config_.device, target.framebuffer, nullptr);
    }
    render_targets_.clear();
    if (target_render_pass_) {
        vkDestroyRenderPass(config_.device, target_render_pass_, nullptr);
        target_render_pass_ = VK_NULL_HANDLE;
    }

    /* Cached guest textures are owned by images_; drop the map copies before the loop below
     * destroys the images so no stale handle is reused after shutdown. */
    cached_textures_.clear();
    for (auto& image : images_) {
        if (image.view) vkDestroyImageView(config_.device, image.view, nullptr);
        if (image.sampler) vkDestroySampler(config_.device, image.sampler, nullptr);
        if (image.image) vkDestroyImage(config_.device, image.image, nullptr);
        if (image.memory) vkFreeMemory(config_.device, image.memory, nullptr);
    }
    images_.clear();
    fence_in_use_.clear();
    for (auto& [key, sampler] : guest_sampler_cache_)
        if (sampler) vkDestroySampler(config_.device, sampler, nullptr);
    guest_sampler_cache_.clear();

    // Destroy shader modules
    for (auto& [hash, module] : shader_cache_) {
        if (module.module) vkDestroyShaderModule(config_.device, module.module, nullptr);
    }
    shader_cache_.clear();

    for (auto& [hash, pipeline] : translated_pipelines_) {
        if (pipeline.pipeline) vkDestroyPipeline(config_.device, pipeline.pipeline, nullptr);
        if (pipeline.layout) vkDestroyPipelineLayout(config_.device, pipeline.layout, nullptr);
    }
    translated_pipelines_.clear();

    // Destroy framebuffers
    for (auto fb : config_.swapchain_framebuffers) {
        if (fb) vkDestroyFramebuffer(config_.device, fb, nullptr);
    }
    config_.swapchain_framebuffers.clear();

    // Destroy render pass
    if (config_.render_pass) {
        vkDestroyRenderPass(config_.device, config_.render_pass, nullptr);
        config_.render_pass = VK_NULL_HANDLE;
    }

    /* The command pool, the semaphores and the fences belong to the device owner (p2gpu.cpp
     * creates them and cleanupVulkan() destroys them). Destroying them here too freed the same
     * objects twice and made p2_gpu_destroy() abort (2026-12-14 (oi)). */
    config_.device = VK_NULL_HANDLE;
}

bool Renderer::submitCommandBuffer(const CommandProcessorState& cp_state,
                                   const uint8_t*, size_t) {
    // Get current frame resources
    size_t frame = config_.current_frame;
    VkCommandBuffer cmd = config_.command_buffers[frame];
    VkFence fence = config_.in_flight_fences[frame];

    // Wait for all draw slots and the fence, then publish the latched texture to every set.
    waitAllDrawSlots();
    applyPendingTextureAll();
    vkResetFences(config_.device, 1, &fence);

    // Reset command buffer
    vkResetCommandBuffer(cmd, 0);

    // Begin command buffer
    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    VkResult result = vkBeginCommandBuffer(cmd, &begin_info);
    if (result != VK_SUCCESS) {
        return false;
    }

    // Begin render pass
    VkRenderPassBeginInfo rp_info = {};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_info.renderPass = config_.render_pass;
    rp_info.framebuffer = config_.swapchain_framebuffers.empty() ?
        VK_NULL_HANDLE : config_.swapchain_framebuffers[frame % config_.swapchain_framebuffers.size()];
    rp_info.renderArea.offset = {0, 0};
    rp_info.renderArea.extent = config_.swapchain_extent;

    VkClearValue clear_color = {{{0.0f, 0.0f, 0.0f, 1.0f}}};
    rp_info.clearValueCount = 1;
    rp_info.pClearValues = &clear_color;

    vkCmdBeginRenderPass(cmd, &rp_info, VK_SUBPASS_CONTENTS_INLINE);

    // Set viewport and scissor
    VkViewport viewport = {};
    viewport.x = 0;
    viewport.y = 0;
    viewport.width = static_cast<float>(config_.swapchain_extent.width);
    viewport.height = static_cast<float>(config_.swapchain_extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);

    VkRect2D scissor = {};
    scissor.offset = {0, 0};
    scissor.extent = config_.swapchain_extent;
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    // Build pipeline key from CP state
    PipelineKey key;
    key.vs_hash = cp_state.bound_vs.gpu_addr; // Simplified hash
    key.ps_hash = cp_state.bound_ps.gpu_addr;
    key.rt_format = config_.swapchain_format;
    key.rt_count = 1;
    key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    // Get or create pipeline
    VulkanPipeline pipeline = getOrCreatePipeline(key);

    // Bind pipeline
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);

    // Bind descriptor set
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipeline.layout, 0, 1, &pipeline.desc_set, 0, nullptr);

    // Record draw commands
    recordDrawCommands(cmd, cp_state, key);

    // End render pass
    vkCmdEndRenderPass(cmd);

    // End command buffer
    result = vkEndCommandBuffer(cmd);
    if (result != VK_SUCCESS) {
        return false;
    }

    // Submit
    VkSubmitInfo submit_info = {};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &config_.image_available_semaphores[frame];
    VkPipelineStageFlags wait_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    submit_info.pWaitDstStageMask = &wait_stages;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &config_.render_finished_semaphores[frame];

    result = vkQueueSubmit(config_.graphics_queue, 1, &submit_info, fence);
    if (result != VK_SUCCESS) {
        return false;
    }
    if (frame < fence_in_use_.size())
        fence_in_use_[frame] = 1;

    stats_.frames_rendered++;
    config_.current_frame = (config_.current_frame + 1) % config_.max_frames_in_flight;

    return true;
}

VkResult Renderer::present() {
    size_t frame = config_.current_frame;

    VkPresentInfoKHR present_info = {};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &config_.render_finished_semaphores[frame];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &config_.swapchain;
    present_info.pImageIndices = nullptr; // Would need current image index

    return vkQueuePresentKHR(config_.present_queue, &present_info);
}

VulkanBuffer Renderer::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                    VkMemoryPropertyFlags properties) {
    VulkanBuffer buffer;
    buffer.size = size;
    buffer.usage = usage;
    buffer.properties = properties;

    VkBufferCreateInfo buffer_info = {};
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.size = size;
    buffer_info.usage = usage;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkResult result = vkCreateBuffer(config_.device, &buffer_info, nullptr, &buffer.buffer);
    if (result != VK_SUCCESS) {
        return buffer;
    }

    VkMemoryRequirements mem_reqs;
    vkGetBufferMemoryRequirements(config_.device, buffer.buffer, &mem_reqs);

    VkMemoryAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = mem_reqs.size;
    alloc_info.memoryTypeIndex = findMemoryType(mem_reqs.memoryTypeBits, properties);

    result = vkAllocateMemory(config_.device, &alloc_info, nullptr, &buffer.memory);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(config_.device, buffer.buffer, nullptr);
        buffer.buffer = VK_NULL_HANDLE;
        return buffer;
    }

    vkBindBufferMemory(config_.device, buffer.buffer, buffer.memory, 0);

    if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        vkMapMemory(config_.device, buffer.memory, 0, size, 0, &buffer.mapped);
    }

    stats_.memory_allocated_bytes += size;

    {
        std::lock_guard<std::mutex> lock(resource_mutex_);
        buffers_.push_back(buffer);
    }

    return buffer;
}

void Renderer::destroyBuffer(VulkanBuffer& buffer) {
    /* A buffer can still be read by a two-slot translated draw when a resource cache evicts
     * it; retire the in-flight slots first so no destruction races the GPU. */
    waitAllDrawSlots();
    if (buffer.buffer) {
        /* A destroyed buffer must also leave the tracking list, or shutdown() frees it again
         * (staging buffers from updateImageFromGuest did exactly that, 2026-12-14 (ok)). */
        {
            std::lock_guard<std::mutex> lock(resource_mutex_);
            buffers_.erase(std::remove_if(buffers_.begin(), buffers_.end(),
                                          [&](const VulkanBuffer& b) {
                                              return b.buffer == buffer.buffer;
                                          }),
                           buffers_.end());
        }
        vkDestroyBuffer(config_.device, buffer.buffer, nullptr);
        buffer.buffer = VK_NULL_HANDLE;
    }
    if (buffer.memory) {
        vkFreeMemory(config_.device, buffer.memory, nullptr);
        buffer.memory = VK_NULL_HANDLE;
    }
    buffer.mapped = nullptr;
}

void Renderer::updateBuffer(VulkanBuffer& buffer, const void* data, VkDeviceSize size,
                            VkDeviceSize offset) {
    if (buffer.mapped) {
        memcpy(static_cast<char*>(buffer.mapped) + offset, data, size);
    } else {
        // Staging buffer upload
        VulkanBuffer staging = createBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (staging.mapped) {
            memcpy(staging.mapped, data, size);
            VkCommandBuffer cmd = beginSingleTimeCommands();
            VkBufferCopy copy = {0, offset, size};
            vkCmdCopyBuffer(cmd, staging.buffer, buffer.buffer, 1, &copy);
            endSingleTimeCommands(cmd);
        }
        destroyBuffer(staging);
    }
}

VulkanImage Renderer::createImage(uint32_t width, uint32_t height, VkFormat format,
                                  VkImageUsageFlags usage, VkMemoryPropertyFlags properties,
                                  uint32_t mip_levels, uint32_t array_layers) {
    VulkanImage image;
    image.format = format;
    image.extent = {width, height, 1};
    image.mip_levels = mip_levels;
    image.array_layers = array_layers;
    image.usage = usage;

    VkImageCreateInfo image_info = {};
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = format;
    image_info.extent = image.extent;
    image_info.mipLevels = mip_levels;
    image_info.arrayLayers = array_layers;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = usage;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkResult result = vkCreateImage(config_.device, &image_info, nullptr, &image.image);
    if (result != VK_SUCCESS) {
        return image;
    }

    VkMemoryRequirements mem_reqs;
    vkGetImageMemoryRequirements(config_.device, image.image, &mem_reqs);

    VkMemoryAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = mem_reqs.size;
    alloc_info.memoryTypeIndex = findMemoryType(mem_reqs.memoryTypeBits, properties);

    result = vkAllocateMemory(config_.device, &alloc_info, nullptr, &image.memory);
    if (result != VK_SUCCESS) {
        vkDestroyImage(config_.device, image.image, nullptr);
        image.image = VK_NULL_HANDLE;
        return image;
    }

    vkBindImageMemory(config_.device, image.image, image.memory, 0);

    // Create image view
    VkImageViewCreateInfo view_info = {};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = image.image;
    view_info.viewType = array_layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = format;
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_info.subresourceRange.baseMipLevel = 0;
    view_info.subresourceRange.levelCount = mip_levels;
    view_info.subresourceRange.baseArrayLayer = 0;
    view_info.subresourceRange.layerCount = array_layers;

    result = vkCreateImageView(config_.device, &view_info, nullptr, &image.view);
    if (result != VK_SUCCESS) {
        vkDestroyImage(config_.device, image.image, nullptr);
        vkFreeMemory(config_.device, image.memory, nullptr);
        image.image = VK_NULL_HANDLE;
        image.memory = VK_NULL_HANDLE;
        return image;
    }

    // Create default sampler
    VkSamplerCreateInfo sampler_info = {};
    sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_info.anisotropyEnable = VK_TRUE;
    sampler_info.maxAnisotropy = 16.0f;
    sampler_info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    sampler_info.unnormalizedCoordinates = VK_FALSE;
    sampler_info.compareEnable = VK_FALSE;
    sampler_info.compareOp = VK_COMPARE_OP_ALWAYS;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler_info.minLod = 0.0f;
    sampler_info.maxLod = static_cast<float>(mip_levels);

    vkCreateSampler(config_.device, &sampler_info, nullptr, &image.sampler);

    stats_.memory_allocated_bytes += mem_reqs.size;

    {
        std::lock_guard<std::mutex> lock(resource_mutex_);
        images_.push_back(image);
    }

    return image;
}

VulkanImage Renderer::createImageFromGuestMemory(uint64_t, uint32_t width,
                                                 uint32_t height, VkFormat format,
                                                 const uint8_t* guest_memory) {
    // Create image and upload data from guest memory
    VulkanImage image = createImage(width, height, format,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (image.image && guest_memory) {
        // Calculate size
        VkDeviceSize image_size = width * height * 4; // RGBA8

        // Create staging buffer
        VulkanBuffer staging = createBuffer(image_size,
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

        if (staging.mapped) {
            // Copy from guest memory (assuming it's accessible)
            memcpy(staging.mapped, guest_memory, image_size);

            // Transition image layout
            transitionImageLayout(image.image, format,
                                  VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            // Copy buffer to image
            VkCommandBuffer cmd = beginSingleTimeCommands();
            VkBufferImageCopy region = {};
            region.bufferOffset = 0;
            region.bufferRowLength = 0;
            region.bufferImageHeight = 0;
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.mipLevel = 0;
            region.imageSubresource.baseArrayLayer = 0;
            region.imageSubresource.layerCount = 1;
            region.imageOffset = {0, 0, 0};
            region.imageExtent = {width, height, 1};
            vkCmdCopyBufferToImage(cmd, staging.buffer, image.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            endSingleTimeCommands(cmd);

            // Transition to shader read
            transitionImageLayout(image.image, format,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            destroyBuffer(staging);
        }
    }

    return image;
}

void Renderer::destroyImage(VulkanImage& image) {
    /* ResourceManager can evict a sampled image while a translated draw is in flight; wait for
     * both slots here so every caller obeys the same lifetime rule. */
    waitAllDrawSlots();
    if (image.image) {
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements(config_.device, image.image, &req);
        if (stats_.memory_allocated_bytes >= req.size)
            stats_.memory_allocated_bytes -= req.size;
        /* A destroyed image must leave the tracking list, or shutdown() frees it again. */
        {
            std::lock_guard<std::mutex> lock(resource_mutex_);
            images_.erase(std::remove_if(images_.begin(), images_.end(),
                                         [&](const VulkanImage& tracked) {
                                             return tracked.image == image.image;
                                         }),
                          images_.end());
        }
    }
    if (image.view) vkDestroyImageView(config_.device, image.view, nullptr);
    if (image.sampler) vkDestroySampler(config_.device, image.sampler, nullptr);
    if (image.image) vkDestroyImage(config_.device, image.image, nullptr);
    if (image.memory) vkFreeMemory(config_.device, image.memory, nullptr);
    image = VulkanImage();
}

VulkanPipeline Renderer::getOrCreatePipeline(const PipelineKey& key) {
    auto it = pipeline_cache_.find(key);
    if (it != pipeline_cache_.end()) {
        return it->second;
    }

    VulkanPipeline pipeline = createPipeline(key);
    pipeline_cache_[key] = pipeline;
    stats_.pipelines_created++;
    return pipeline;
}

void Renderer::updateDescriptorSet(VulkanPipeline&, const std::vector<ResourceBindingInfo>&) {
    // Update descriptor set with new resources
    // This would bind uniform buffers, textures, samplers, etc.
}

const uint8_t* Renderer::mapGuestMemory(uint64_t gpu_addr, size_t size) {
    // Find or create mapping
    for (auto& mapping : guest_mappings_) {
        if (gpu_addr >= mapping.gpu_base && gpu_addr + size <= mapping.gpu_base + mapping.size) {
            return mapping.host_ptr + (gpu_addr - mapping.gpu_base);
        }
    }
    return nullptr;
}

void Renderer::unmapGuestMemory() {
    // No-op for now
}

VkShaderModule Renderer::createShaderModule(const std::vector<uint32_t>& spirv) {
    VkShaderModuleCreateInfo create_info = {};
    create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    create_info.codeSize = spirv.size() * sizeof(uint32_t);
    create_info.pCode = spirv.data();

    VkShaderModule module;
    VkResult result = vkCreateShaderModule(config_.device, &create_info, nullptr, &module);
    if (result != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return module;
}

VkPipelineLayout Renderer::createPipelineLayout(VkDescriptorSetLayout desc_set_layout) {
    VkPipelineLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &desc_set_layout;

    VkPipelineLayout layout;
    vkCreatePipelineLayout(config_.device, &layout_info, nullptr, &layout);
    return layout;
}

VkDescriptorSetLayout Renderer::createDescriptorSetLayout() {
    // Already created in initialize
    return desc_set_layout_;
}

VkDescriptorPool Renderer::createDescriptorPool() {
    // Already created in initialize
    return desc_pool_;
}

VkDescriptorSet Renderer::allocateDescriptorSet(VkDescriptorPool pool,
                                                VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc_info.descriptorPool = pool;
    alloc_info.descriptorSetCount = 1;
    alloc_info.pSetLayouts = &layout;

    VkDescriptorSet set;
    vkAllocateDescriptorSets(config_.device, &alloc_info, &set);
    return set;
}

VkRenderPass Renderer::createRenderPass(VkFormat format) {
    VkAttachmentDescription color_attachment = {};
    color_attachment.format = format;
    color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* A present layout belongs to a swapchain image. Headless renders into an ordinary image,
     * and no barrier may move that image to PRESENT_SRC_KHR, so the pass ends in the layout the
     * readback expects (2026-12-14 (oi)). */
    color_attachment.finalLayout = config_.swapchain ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                                     : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_ref = {};
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dependency = {};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = 0;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo render_pass_info = {};
    render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    render_pass_info.attachmentCount = 1;
    render_pass_info.pAttachments = &color_attachment;
    render_pass_info.subpassCount = 1;
    render_pass_info.pSubpasses = &subpass;
    render_pass_info.dependencyCount = 1;
    render_pass_info.pDependencies = &dependency;

    VkRenderPass render_pass;
    vkCreateRenderPass(config_.device, &render_pass_info, nullptr, &render_pass);
    return render_pass;
}

/* A LOAD pass for persistent named targets: the image already holds the previous draw's
 * pixels, so only the attachment format, sample count and subpass layout matter for pipeline
 * compatibility with the CLEAR pass the pipelines were created against. */
VkRenderPass Renderer::createTargetRenderPass(VkFormat format) {
    VkAttachmentDescription color_attachment = {};
    color_attachment.format = format;
    color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_ref = {};
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dependency = {};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = 0;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo render_pass_info = {};
    render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    render_pass_info.attachmentCount = 1;
    render_pass_info.pAttachments = &color_attachment;
    render_pass_info.subpassCount = 1;
    render_pass_info.pSubpasses = &subpass;
    render_pass_info.dependencyCount = 1;
    render_pass_info.pDependencies = &dependency;

    VkRenderPass render_pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(config_.device, &render_pass_info, nullptr, &render_pass) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return render_pass;
}

void Renderer::recordImageBarrier(VkCommandBuffer cmd, VkImage image,
                                  VkImageLayout old_layout, VkImageLayout new_layout) {
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &barrier);
}

VkFramebuffer Renderer::createFramebuffer(VkImageView view, VkExtent2D extent) {
    VkFramebufferCreateInfo fb_info = {};
    fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_info.renderPass = config_.render_pass;
    fb_info.attachmentCount = 1;
    fb_info.pAttachments = &view;
    fb_info.width = extent.width;
    fb_info.height = extent.height;
    fb_info.layers = 1;

    VkFramebuffer framebuffer;
    vkCreateFramebuffer(config_.device, &fb_info, nullptr, &framebuffer);
    return framebuffer;
}

VkCommandBuffer Renderer::beginSingleTimeCommands() {
    VkCommandBufferAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandPool = config_.command_pool;
    alloc_info.commandBufferCount = 1;

    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(config_.device, &alloc_info, &cmd);

    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    vkBeginCommandBuffer(cmd, &begin_info);
    return cmd;
}

void Renderer::endSingleTimeCommands(VkCommandBuffer cmd) {
    vkEndCommandBuffer(cmd);

    VkSubmitInfo submit_info = {};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;

    VkFence fence;
    VkFenceCreateInfo fence_info = {};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(config_.device, &fence_info, nullptr, &fence);

    vkQueueSubmit(config_.graphics_queue, 1, &submit_info, fence);
    vkWaitForFences(config_.device, 1, &fence, VK_TRUE, UINT64_MAX);

    vkDestroyFence(config_.device, fence, nullptr);
    vkFreeCommandBuffers(config_.device, config_.command_pool, 1, &cmd);
}

void Renderer::transitionImageLayout(VkImage image, VkFormat,
                                     VkImageLayout old_layout, VkImageLayout new_layout) {
    VkCommandBuffer cmd = beginSingleTimeCommands();

    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;

    VkPipelineStageFlags src_stage, dst_stage;

    if (old_layout == VK_IMAGE_LAYOUT_UNDEFINED && new_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    } else if (old_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && new_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dst_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    } else {
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = 0;
        src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    }

    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    endSingleTimeCommands(cmd);
}

void Renderer::copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t width, uint32_t height) {
    VkCommandBuffer cmd = beginSingleTimeCommands();

    VkBufferImageCopy region = {};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {width, height, 1};

    vkCmdCopyBufferToImage(cmd, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    endSingleTimeCommands(cmd);
}

uint32_t Renderer::findMemoryType(uint32_t type_filter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(config_.physical_device, &mem_props);

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if ((type_filter & (1 << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return 0;
}

VkFormat Renderer::findSupportedFormat(const std::vector<VkFormat>& candidates,
                                       VkImageTiling tiling,
                                       VkFormatFeatureFlags features) {
    for (VkFormat format : candidates) {
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(config_.physical_device, format, &props);

        if (tiling == VK_IMAGE_TILING_LINEAR && (props.linearTilingFeatures & features) == features) {
            return format;
        } else if (tiling == VK_IMAGE_TILING_OPTIMAL && (props.optimalTilingFeatures & features) == features) {
            return format;
        }
    }
    return VK_FORMAT_UNDEFINED;
}

VulkanPipeline Renderer::createPipeline(const PipelineKey& key) {
    /* The bootstrap pass-through shaders, both validated by spirv-val in the gpu_frame test. */
    return createGraphicsPipeline(key, buildBootstrapVertexShader(),
                                  buildBootstrapFragmentShader());
}

VulkanPipeline Renderer::createGraphicsPipeline(const PipelineKey& key,
                                                const std::vector<uint32_t>& vs_spirv,
                                                const std::vector<uint32_t>& ps_spirv) {
    VulkanPipeline pipeline;

    VkShaderModule vs_module = createShaderModule(vs_spirv);
    VkShaderModule ps_module = createShaderModule(ps_spirv);
    if (!vs_module || !ps_module) {
        if (vs_module) vkDestroyShaderModule(config_.device, vs_module, nullptr);
        if (ps_module) vkDestroyShaderModule(config_.device, ps_module, nullptr);
        return pipeline;
    }

    // Pipeline layout
    pipeline.layout = createPipelineLayout(desc_set_layout_);

    // Pipeline create info
    VkPipelineShaderStageCreateInfo shader_stages[2] = {};

    // Vertex shader
    shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stages[0].module = vs_module;
    shader_stages[0].pName = "main";

    // Fragment shader
    shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shader_stages[1].module = ps_module;
    shader_stages[1].pName = "main";

    const VkVertexInputBindingDescription bootstrap_binding = {
        0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription bootstrap_attributes[3] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16},
        {2, 0, VK_FORMAT_R32G32_SFLOAT, 32},
    };

    // Vertex input: the decoded V# layout, or the bootstrap interleaved stream.
    const bool decoded_layout = key.vertex_binding_count != 0;
    VkPipelineVertexInputStateCreateInfo vertex_input = {};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    std::vector<VkVertexInputBindingDescription> used_bindings;
    std::vector<VkVertexInputAttributeDescription> used_attributes;
    if (decoded_layout) {
        for (uint32_t i = 0; i < key.vertex_binding_count; i++) {
            used_bindings.push_back({key.vertex_bindings[i].binding,
                                     key.vertex_bindings[i].stride,
                                     key.vertex_bindings[i].input_rate});
        }
        for (uint32_t i = 0; i < key.vertex_attribute_count; i++) {
            used_attributes.push_back({key.vertex_attributes[i].location,
                                       key.vertex_attributes[i].binding,
                                       key.vertex_attributes[i].format,
                                       key.vertex_attributes[i].offset});
        }
    } else {
        used_bindings.push_back(bootstrap_binding);
        used_attributes.assign(bootstrap_attributes, bootstrap_attributes + 3);
    }
    vertex_input.vertexBindingDescriptionCount = static_cast<uint32_t>(used_bindings.size());
    vertex_input.pVertexBindingDescriptions = used_bindings.data();
    vertex_input.vertexAttributeDescriptionCount = static_cast<uint32_t>(used_attributes.size());
    vertex_input.pVertexAttributeDescriptions = used_attributes.data();

    // Input assembly
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {};
    input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    input_assembly.topology = key.topology;
    input_assembly.primitiveRestartEnable = VK_FALSE;

    // Viewport/scissor (dynamic)
    VkPipelineViewportStateCreateInfo viewport_state = {};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = 1;
    viewport_state.scissorCount = 1;
    // Rasterizer
    VkPipelineRasterizationStateCreateInfo rasterizer = {};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.depthBiasEnable = VK_FALSE;

    // Multisample
    VkPipelineMultisampleStateCreateInfo multisample = {};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.sampleShadingEnable = VK_FALSE;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Color blend
    VkPipelineColorBlendAttachmentState color_blend = {};
    color_blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    const BlendState blend = decodeBlendControl(key.blend_control);
    color_blend.blendEnable = blend.enable ? VK_TRUE : VK_FALSE;
    if (blend.enable) {
        /* The guest's own factors and ops: 0x40000504 is SrcAlpha/OneMinusSrcAlpha
         * ADD (source-over) and 0x40000104 is SrcAlpha/One ADD (additive glow).
         * With separate_alpha_blend clear the alpha fields reuse the color ones
         * (shadPS4 vk_graphics_pipeline.cpp:304-316). */
        color_blend.srcColorBlendFactor = vkBlendFactor(blend.src_color);
        color_blend.dstColorBlendFactor = vkBlendFactor(blend.dst_color);
        color_blend.colorBlendOp = vkBlendOp(blend.color_op);
        color_blend.srcAlphaBlendFactor = vkBlendFactor(blend.src_alpha);
        color_blend.dstAlphaBlendFactor = vkBlendFactor(blend.dst_alpha);
        color_blend.alphaBlendOp = vkBlendOp(blend.alpha_op);
    }

    VkPipelineColorBlendStateCreateInfo color_blend_state = {};
    color_blend_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    color_blend_state.logicOpEnable = VK_FALSE;
    color_blend_state.attachmentCount = 1;
    color_blend_state.pAttachments = &color_blend;

    // Dynamic state
    VkDynamicState dynamic_states[] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    VkPipelineDynamicStateCreateInfo dynamic_state = {};
    dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic_state.dynamicStateCount = 2;
    dynamic_state.pDynamicStates = dynamic_states;

    // Create pipeline
    VkGraphicsPipelineCreateInfo pipeline_info = {};
    pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = shader_stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &rasterizer;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pColorBlendState = &color_blend_state;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = pipeline.layout;
    pipeline_info.renderPass = config_.render_pass;
    pipeline_info.subpass = 0;

    const VkResult created = vkCreateGraphicsPipelines(config_.device, VK_NULL_HANDLE, 1,
                                                        &pipeline_info, nullptr, &pipeline.pipeline);
    vkDestroyShaderModule(config_.device, vs_module, nullptr);
    vkDestroyShaderModule(config_.device, ps_module, nullptr);
    if (created != VK_SUCCESS) {
        pipeline.pipeline = VK_NULL_HANDLE;
    }

    pipeline.desc_set_layout = desc_set_layout_;
    pipeline.desc_pool = desc_pool_;
    pipeline.desc_set = desc_sets_[config_.current_frame];

    return pipeline;
}

static uint64_t hashSpirv(const std::vector<uint32_t>& words) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t w : words) {
        h ^= w;
        h *= 1099511628211ull;
    }
    return h;
}

bool Renderer::drawTranslated(const TranslatedDraw& draw, char* err, size_t err_len) {
    if (!config_.device) {
        snprintf(err, err ? err_len : 0, "No render target");
        return false;
    }
    if (!draw.vs || !draw.ps || draw.vs->empty() || draw.ps->empty() || !draw.indices ||
        draw.index_count < 3 || draw.binding_count == 0 || draw.binding_count > 4 ||
        draw.stream_count != draw.binding_count || draw.attribute_count == 0) {
        snprintf(err, err ? err_len : 0, "Empty translated draw");
        return false;
    }

    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    switch (draw.primitive_type) {
    case 4u: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case 6u: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    default:
        snprintf(err, err ? err_len : 0,
                 "translated draw: VGT_PRIMITIVE_TYPE %u is not a triangle list or strip",
                 draw.primitive_type);
        return false;
    }

    PipelineKey key;
    key.topology = topology;
    key.vs_hash = hashSpirv(*draw.vs);
    key.ps_hash = hashSpirv(*draw.ps);
    key.rt_format = config_.swapchain_format;
    key.rt_count = 1;
    key.blend_control = draw.blend_control;
    key.vertex_binding_count = draw.binding_count;
    key.vertex_attribute_count = draw.attribute_count;
    for (uint32_t i = 0; i < draw.binding_count; i++) {
        key.vertex_bindings[i].binding = draw.bindings[i].binding;
        key.vertex_bindings[i].stride = draw.bindings[i].stride;
        key.vertex_bindings[i].input_rate = draw.bindings[i].inputRate;
    }
    for (uint32_t i = 0; i < draw.attribute_count; i++) {
        key.vertex_attributes[i].location = draw.attributes[i].location;
        key.vertex_attributes[i].binding = draw.attributes[i].binding;
        key.vertex_attributes[i].format = draw.attributes[i].format;
        key.vertex_attributes[i].offset = draw.attributes[i].offset;
    }

    const uint64_t hash = PipelineKeyHash{}(key);
    auto cached = translated_pipelines_.find(hash);
    if (cached == translated_pipelines_.end()) {
        VulkanPipeline created = createGraphicsPipeline(key, *draw.vs, *draw.ps);
        if (!created.pipeline) {
            if (created.layout) vkDestroyPipelineLayout(config_.device, created.layout, nullptr);
            snprintf(err, err ? err_len : 0, "Translated pipeline creation failed");
            return false;
        }
        cached = translated_pipelines_.emplace(hash, created).first;
        stats_.pipelines_created++;
    }

    const bool named_target = draw.target_gpu_addr != 0;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkRenderPass render_pass = config_.render_pass;
    RenderTarget* rt = nullptr;
    if (named_target) {
        auto it = render_targets_.find(draw.target_gpu_addr);
        if (it == render_targets_.end()) {
            if (!target_render_pass_)
                target_render_pass_ = createTargetRenderPass(config_.swapchain_format);
            if (!target_render_pass_) {
                snprintf(err, err ? err_len : 0, "Target render pass creation failed");
                return false;
            }
            const uint32_t target_w = draw.target_width ? draw.target_width
                                                        : config_.swapchain_extent.width;
            const uint32_t target_h = draw.target_height ? draw.target_height
                                                          : config_.swapchain_extent.height;
            RenderTarget created;
            created.image = createImage(target_w, target_h, config_.swapchain_format,
                                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                            VK_IMAGE_USAGE_SAMPLED_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (!created.image.image || !created.image.view) {
                snprintf(err, err ? err_len : 0, "Render target 0x%llx image creation failed",
                         (unsigned long long)draw.target_gpu_addr);
                return false;
            }
            VkFramebufferCreateInfo fb_info = {};
            fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fb_info.renderPass = target_render_pass_;
            fb_info.attachmentCount = 1;
            fb_info.pAttachments = &created.image.view;
            fb_info.width = target_w;
            fb_info.height = target_h;
            fb_info.layers = 1;
            if (vkCreateFramebuffer(config_.device, &fb_info, nullptr, &created.framebuffer) !=
                VK_SUCCESS) {
                snprintf(err, err ? err_len : 0, "Render target 0x%llx framebuffer creation failed",
                         (unsigned long long)draw.target_gpu_addr);
                return false;
            }
            it = render_targets_.emplace(draw.target_gpu_addr, created).first;
        }
        rt = &it->second;
        framebuffer = rt->framebuffer;
        render_pass = target_render_pass_;
        for (uint32_t i = 0; i < draw.sampled_target_count; i++) {
            if (draw.sampled_target_addrs[i] == draw.target_gpu_addr) {
                snprintf(err, err ? err_len : 0, "translated draw: target 0x%llx samples itself",
                         (unsigned long long)draw.target_gpu_addr);
                return false;
            }
        }
    } else {
        framebuffer = target_fb_ ? target_fb_ :
            (config_.swapchain_framebuffers.empty() ? VK_NULL_HANDLE :
             config_.swapchain_framebuffers[config_.current_frame %
                                            config_.swapchain_framebuffers.size()]);
    }
    if (!framebuffer) {
        snprintf(err, err ? err_len : 0, "No render target");
        return false;
    }

    const size_t frame = config_.current_frame;
    VkCommandBuffer cmd = config_.command_buffers[frame];
    VkFence fence = config_.in_flight_fences[frame];
    const double tw0 = draw_now_ms();
    if (!named_target) {
        /* Headless/swapchain draws each clear the one shared target, so the two slots cannot
         * overlap them; wait for every in-flight slot instead of one image barrier. */
        waitAllDrawSlots();
    } else if (frame < fence_in_use_.size() && fence_in_use_[frame]) {
        if (vkWaitForFences(config_.device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            snprintf(err, err ? err_len : 0, "Draw fence wait failed");
            return false;
        }
        fence_in_use_[frame] = 0;
    }
    const double t_rec0 = draw_now_ms();
    stats_.draw_wait_ms += t_rec0 - tw0;

    /* Only this slot's previous draw has to be complete (fence above): its UBO, vertex streams,
     * index buffer and descriptor set are private to the slot, so the other slot's draw may still
     * be executing on the GPU while this one is recorded. The fence is reset only immediately
     * before the submit, so a recording failure leaves the slot fence signaled and waitable. */
    VulkanBuffer& vs_ubo = translated_ubos_[frame];
    VulkanBuffer& ps_ubo = translated_ps_ubos_[frame];
    if (!vs_ubo.buffer || !vs_ubo.mapped || !ps_ubo.buffer || !ps_ubo.mapped) {
        snprintf(err, err ? err_len : 0, "User-constant buffer missing");
        return false;
    }
    updateBuffer(vs_ubo, draw.constants.data(), kTranslatedConstantDwords * 4u);
    updateBuffer(ps_ubo, draw.ps_constants.data(), kTranslatedConstantDwords * 4u);
    ensureSlotTexture(frame);
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Command buffer begin failed");
        return false;
    }

    std::array<RenderTarget*, kTranslatedImageSlots> sampled_rts{};
    std::array<VkImageLayout, kTranslatedImageSlots> sampled_new_layouts{};
    uint32_t sampled_rt_count = 0;
    VkClearValue clear = {};
    clear.color.float32[0] = 0.1f;
    clear.color.float32[1] = 0.2f;
    clear.color.float32[2] = 0.3f;
    clear.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rp_info = {};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_info.renderPass = render_pass;
    rp_info.framebuffer = framebuffer;
    rp_info.renderArea.extent = config_.swapchain_extent;
    if (named_target && rt) {
        rp_info.renderArea.extent.width = rt->image.extent.width;
        rp_info.renderArea.extent.height = rt->image.extent.height;
        /* A named target's content persists across draws: only its first use is cleared (to
         * transparent black); every later draw accumulates into it through a LOAD pass. */
        if (!rt->cleared) {
            recordImageBarrier(cmd, rt->image.image, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue zero = {};
            VkImageSubresourceRange range = {};
            range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            range.levelCount = 1;
            range.layerCount = 1;
            vkCmdClearColorImage(cmd, rt->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &zero, 1, &range);
            recordImageBarrier(cmd, rt->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        } else if (rt->image.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            recordImageBarrier(cmd, rt->image.image, rt->image.layout,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        } else {
            /* Two draws into the same target can now be in flight at once (one per slot). A
             * pipeline barrier in submission order makes this draw's colour writes wait for the
             * previous submission's writes; without it the two render passes may overlap. */
            VkImageMemoryBarrier wb = {};
            wb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            wb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            wb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            wb.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            wb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            wb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            wb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            wb.image = rt->image.image;
            wb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            wb.subresourceRange.levelCount = 1;
            wb.subresourceRange.layerCount = 1;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &wb);
        }
        rp_info.clearValueCount = 0;
        rp_info.pClearValues = nullptr;
    } else {
        rp_info.clearValueCount = 1;
        rp_info.pClearValues = &clear;
    }
    /* A draw bound to a named target samples that target through its sampled-target branch;
     * a draw bound to the headless/swapchain target can still sample a rendered named target.
     * The sampled image's barrier belongs to the draw, not to the destination, so move it to
     * SHADER_READ_ONLY regardless of which framebuffer this draw uses. */
    for (uint32_t i = 0; i < draw.sampled_target_count; i++) {
        const uint64_t addr = draw.sampled_target_addrs[i];
        if (addr == 0 || sampled_rt_count >= sampled_rts.size())
            continue;
        auto sit = render_targets_.find(addr);
        if (sit == render_targets_.end())
            continue;
        RenderTarget* srt = &sit->second;
        bool seen = false;
        for (uint32_t j = 0; j < sampled_rt_count; j++)
            if (sampled_rts[j] == srt) seen = true;
        if (seen)
            continue;
        sampled_rts[sampled_rt_count] = srt;
        sampled_new_layouts[sampled_rt_count] = VK_IMAGE_LAYOUT_UNDEFINED;
        if (srt->image.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            recordImageBarrier(cmd, srt->image.image, srt->image.layout,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            sampled_new_layouts[sampled_rt_count] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        sampled_rt_count++;
    }
    vkCmdBeginRenderPass(cmd, &rp_info, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport = {};
    if (draw.guest_viewport &&
        (draw.viewport_xscale != 0.0f || draw.viewport_xoffset != 0.0f)) {
        /* GCN viewport: x = ndc*xscale + xoffset in 1920x1080 pixels (top-left origin),
         * mapped onto the diagnostic canvas.  The guest's Y scale is negative, which is a
         * negative Vulkan viewport height. */
        const float cx = (float)config_.swapchain_extent.width / 1920.0f;
        const float cy = (float)config_.swapchain_extent.height / 1080.0f;
        viewport.x = (draw.viewport_xoffset - draw.viewport_xscale) * cx;
        viewport.y = (draw.viewport_yoffset - draw.viewport_yscale) * cy;
        viewport.width = 2.0f * draw.viewport_xscale * cx;
        viewport.height = 2.0f * draw.viewport_yscale * cy;
    } else {
        viewport.width = (float)config_.swapchain_extent.width;
        viewport.height = (float)config_.swapchain_extent.height;
    }
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor = {};
    scissor.extent = config_.swapchain_extent;
    if (named_target && rt) {
        scissor.extent.width = rt->image.extent.width;
        scissor.extent.height = rt->image.extent.height;
    }
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cached->second.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cached->second.layout, 0, 1,
                            &desc_sets_[frame], 0, nullptr);

    VkDeviceSize offsets[4] = {0, 0, 0, 0};
    VkBuffer buffers[4] = {};
    auto& slot_vbufs = translated_vbufs_[frame];
    for (uint32_t i = 0; i < draw.binding_count; i++) {
        const size_t bytes = draw.streams[i].bytes ? draw.streams[i].bytes : 1;
        if (!slot_vbufs[i].buffer || slot_vbufs[i].size < bytes) {
            /* Replacing the slot's buffer must release the previous one: createBuffer()
             * tracks its allocation in buffers_ until shutdown, so overwriting the handle
             * leaked the old memory whenever a draw's stream grew.  Waiting for the draw
             * slots first keeps the old buffer alive until its last GPU read finishes. */
            if (slot_vbufs[i].buffer)
                destroyBuffer(slot_vbufs[i]);
            slot_vbufs[i] = createBuffer(
                bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (!slot_vbufs[i].buffer || !slot_vbufs[i].mapped) {
            snprintf(err, err ? err_len : 0, "Vertex stream %u creation failed", i);
            return false;
        }
        updateBuffer(slot_vbufs[i], draw.streams[i].data, draw.streams[i].bytes);
        buffers[i] = slot_vbufs[i].buffer;
    }
    vkCmdBindVertexBuffers(cmd, 0, draw.binding_count, buffers, offsets);

    const VkDeviceSize ib_bytes = (VkDeviceSize)draw.index_count * sizeof(uint16_t);
    VulkanBuffer& slot_ibuf = translated_ibufs_[frame];
    if (!slot_ibuf.buffer || slot_ibuf.size < ib_bytes) {
        if (slot_ibuf.buffer)
            destroyBuffer(slot_ibuf);
        slot_ibuf = createBuffer(
            ib_bytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (!slot_ibuf.buffer || !slot_ibuf.mapped) {
        snprintf(err, err ? err_len : 0, "Index buffer creation failed");
        return false;
    }
    updateBuffer(slot_ibuf, draw.indices, ib_bytes);
    vkCmdBindIndexBuffer(cmd, slot_ibuf.buffer, 0, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(cmd, draw.index_count, 1, 0, 0, 0);
    vkCmdEndRenderPass(cmd);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Command buffer end failed");
        return false;
    }
    const double t_rec1 = draw_now_ms();
    stats_.draw_record_ms += t_rec1 - t_rec0;
    if (vkResetFences(config_.device, 1, &fence) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Draw fence reset failed");
        return false;
    }
    VkSubmitInfo submit_info = {};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    const VkResult submit_result = vkQueueSubmit(config_.graphics_queue, 1, &submit_info, fence);
    const double t_sub1 = draw_now_ms();
    stats_.draw_submit_ms += t_sub1 - t_rec1;
    if (submit_result != VK_SUCCESS) {
        fprintf(stderr,
                "[gpu] submit failed result=%d target=0x%llx indices=%u streams=%u/%zu/%zu/%zu "
                "pipelines_created=%llu images=%zu buffers=%zu cached_textures=%zu memory=%llu\n",
                (int)submit_result, (unsigned long long)draw.target_gpu_addr, draw.index_count,
                draw.binding_count, draw.streams[0].bytes, draw.streams[1].bytes,
                draw.streams[2].bytes, (unsigned long long)stats_.pipelines_created,
                images_.size(), buffers_.size(), cached_textures_.size(),
                (unsigned long long)stats_.memory_allocated_bytes);
        snprintf(err, err ? err_len : 0, "Translated draw submit failed");
        return false;
    }
    if (frame < fence_in_use_.size())
        fence_in_use_[frame] = 1;
    /* No per-draw fence wait: this slot's fence is waited when the same slot is reused two draws
     * later. The readback command buffer is submitted to the same queue, so its own fence wait
     * orders the host read after every draw submitted earlier. */
    stats_.translated_draws_timed++;
    last_target_addr_ = draw.target_gpu_addr;
    if (named_target && rt) {
        rt->image.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rt->cleared = true;
        if (stats_.named_target_draws == 0)
            fprintf(stderr,
                    "[gpu] first named target 0x%llx: viewport %s %g/%g %g/%g, blend %d, "
                    "primitive %u\n",
                    (unsigned long long)draw.target_gpu_addr,
                    draw.guest_viewport ? "guest" : "legacy", draw.viewport_xscale,
                    draw.viewport_xoffset, draw.viewport_yscale, draw.viewport_yoffset,
                    decodeBlendControl(draw.blend_control).enable ? 1 : 0, draw.primitive_type);
        stats_.named_target_draws++;
    }
    for (uint32_t i = 0; i < sampled_rt_count; i++) {
        if (sampled_rts[i] && sampled_new_layouts[i] != VK_IMAGE_LAYOUT_UNDEFINED)
            sampled_rts[i]->image.layout = sampled_new_layouts[i];
    }
    if (draw.sampled_target_count != 0) {
        if (stats_.target_sampled_draws == 0 && sampled_rt_count != 0)
            fprintf(stderr, "[gpu] first target-sampled draw: target 0x%llx samples 0x%llx\n",
                    (unsigned long long)draw.target_gpu_addr,
                    (unsigned long long)draw.sampled_target_addrs[0]);
        stats_.target_sampled_draws++;
    }
    const bool blend_enabled = decodeBlendControl(draw.blend_control).enable;
    if (blend_enabled) {
        if (stats_.blended_draws == 0)
            fprintf(stderr, "[gpu] first blended draw: target 0x%llx\n",
                    (unsigned long long)draw.target_gpu_addr);
        stats_.blended_draws++;
    }
    {
        DrawSummary sum;
        sum.target = draw.target_gpu_addr;
        sum.sampled = draw.sampled_target_addr;
        sum.primitive = draw.primitive_type;
        sum.index_count = draw.index_count;
        sum.blend = blend_enabled;
        sum.guest_viewport = draw.guest_viewport;
        recent_draws_[recent_draw_next_] = sum;
        recent_draw_next_ = (recent_draw_next_ + 1) % recent_draws_.size();
        if (recent_draw_count_ < recent_draws_.size())
            recent_draw_count_++;
    }
    config_.current_frame = (config_.current_frame + 1) % config_.max_frames_in_flight;
    stats_.draws_submitted++;
    return true;
}

bool Renderer::drawIndexed(const Vertex* vertices, uint32_t vertex_count,
                           const uint16_t* indices, uint32_t index_count,
                           char* err, size_t err_len) {
    const VkFramebuffer framebuffer = target_fb_ ? target_fb_ :
        (config_.swapchain_framebuffers.empty() ? VK_NULL_HANDLE :
         config_.swapchain_framebuffers[config_.current_frame % config_.swapchain_framebuffers.size()]);
    if (!config_.device || !framebuffer) {
        snprintf(err, err ? err_len : 0, "No render target");
        return false;
    }
    if (!vertices || vertex_count == 0 || !indices || index_count < 3) {
        snprintf(err, err ? err_len : 0, "Empty draw");
        return false;
    }
    if (!have_draw_pipeline_) {
        PipelineKey key;
        key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        draw_pipeline_ = createPipeline(key);
        have_draw_pipeline_ = draw_pipeline_.pipeline != VK_NULL_HANDLE;
        if (!have_draw_pipeline_) {
            snprintf(err, err ? err_len : 0, "Draw pipeline creation failed");
            return false;
        }
    }

    const VkDeviceSize vb_bytes = (VkDeviceSize)vertex_count * sizeof(Vertex);
    const VkDeviceSize ib_bytes = (VkDeviceSize)index_count * sizeof(uint16_t);
    if (!vbuf_.buffer || vbuf_.size < vb_bytes) {
        const VkDeviceSize cap = vb_bytes > 64u * sizeof(Vertex) ? vb_bytes : 64u * sizeof(Vertex);
        vbuf_ = createBuffer(cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!vbuf_.buffer || !vbuf_.mapped) {
            snprintf(err, err ? err_len : 0, "Vertex buffer creation failed");
            return false;
        }
    }
    if (!ibuf_.buffer || ibuf_.size < ib_bytes) {
        const VkDeviceSize cap = ib_bytes > 256u * sizeof(uint16_t) ? ib_bytes : 256u * sizeof(uint16_t);
        ibuf_ = createBuffer(cap, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!ibuf_.buffer || !ibuf_.mapped) {
            snprintf(err, err ? err_len : 0, "Index buffer creation failed");
            return false;
        }
    }
    updateBuffer(vbuf_, vertices, vb_bytes);
    updateBuffer(ibuf_, indices, ib_bytes);

    const size_t frame = config_.current_frame;
    VkCommandBuffer cmd = config_.command_buffers[frame];
    VkFence fence = config_.in_flight_fences[frame];
    waitAllDrawSlots();
    applyPendingTextureAll();
    vkResetFences(config_.device, 1, &fence);
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Command buffer begin failed");
        return false;
    }

    VkClearValue clear = {};
    clear.color.float32[0] = 0.1f;
    clear.color.float32[1] = 0.2f;
    clear.color.float32[2] = 0.3f;
    clear.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rp_info = {};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_info.renderPass = config_.render_pass;
    rp_info.framebuffer = framebuffer;
    rp_info.renderArea.extent = config_.swapchain_extent;
    rp_info.clearValueCount = 1;
    rp_info.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &rp_info, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport = {};
    viewport.width = (float)config_.swapchain_extent.width;
    viewport.height = (float)config_.swapchain_extent.height;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor = {};
    scissor.extent = config_.swapchain_extent;
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipeline_.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipeline_.layout, 0, 1,
                            &desc_sets_[frame], 0, nullptr);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vbuf_.buffer, &offset);
    vkCmdBindIndexBuffer(cmd, ibuf_.buffer, 0, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(cmd, index_count, 1, 0, 0, 0);
    vkCmdEndRenderPass(cmd);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Command buffer end failed");
        return false;
    }
    VkSubmitInfo submit_info = {};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    if (vkQueueSubmit(config_.graphics_queue, 1, &submit_info, fence) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Draw submit failed");
        return false;
    }
    if (vkWaitForFences(config_.device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
        snprintf(err, err ? err_len : 0, "Draw fence wait failed");
        return false;
    }
    config_.current_frame = (config_.current_frame + 1) % config_.max_frames_in_flight;
    stats_.draws_submitted++;
    return true;
}

void Renderer::takeDrawProfile(unsigned long* draws, double* wait_ms, double* record_ms,
                               double* submit_ms, double* fence_ms) {
    if (draws)
        *draws = (unsigned long)stats_.translated_draws_timed;
    if (wait_ms)
        *wait_ms = stats_.draw_wait_ms;
    if (record_ms)
        *record_ms = stats_.draw_record_ms;
    if (submit_ms)
        *submit_ms = stats_.draw_submit_ms;
    if (fence_ms)
        *fence_ms = stats_.draw_fence_ms;
    stats_.translated_draws_timed = 0;
    stats_.draw_wait_ms = 0.0;
    stats_.draw_record_ms = 0.0;
    stats_.draw_submit_ms = 0.0;
    stats_.draw_fence_ms = 0.0;
}

static uint32_t translatedTextureBinding(uint32_t texture_slot) {
    return texture_slot == 0u ? 1u : 2u + texture_slot; // slots 0..3 -> bindings 1,3,4,5
}

void Renderer::queueTextureBinding(VkImageView view, VkSampler sampler, uint32_t texture_slot) {
    /* The textures for the next draw are latched, not written into every descriptor set at
     * once: with two slots in flight, rewriting the other slot's set would race with its draw.
     * They are applied to a slot's set after that slot's fence wait (ensureSlotTexture). */
    if (texture_slot >= kTranslatedImageSlots)
        return;
    pending_tex_view_[texture_slot] = view;
    pending_tex_sampler_[texture_slot] = sampler;
}

void Renderer::applyTextureBinding(VkDescriptorSet set, VkImageView view, VkSampler sampler,
                                   uint32_t texture_slot) {
    VkDescriptorImageInfo info = {};
    info.sampler = sampler;
    info.imageView = view;
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = translatedTextureBinding(texture_slot);
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(config_.device, 1, &write, 0, nullptr);
}

void Renderer::ensureSlotTexture(size_t frame) {
    if (frame >= desc_sets_.size() || frame >= slot_tex_views_.size())
        return;
    for (uint32_t s = 0; s < kTranslatedImageSlots; s++) {
        if (!pending_tex_view_[s])
            continue;
        if (slot_tex_views_[frame][s] == pending_tex_view_[s] &&
            slot_tex_samplers_[frame][s] == pending_tex_sampler_[s])
            continue;
        applyTextureBinding(desc_sets_[frame], pending_tex_view_[s], pending_tex_sampler_[s], s);
        slot_tex_views_[frame][s] = pending_tex_view_[s];
        slot_tex_samplers_[frame][s] = pending_tex_sampler_[s];
    }
}

void Renderer::waitAllDrawSlots() {
    if (!config_.device)
        return;
    for (size_t i = 0; i < config_.in_flight_fences.size(); i++) {
        const bool tracked = i < fence_in_use_.size();
        if (tracked && !fence_in_use_[i])
            continue;
        if (vkWaitForFences(config_.device, 1, &config_.in_flight_fences[i], VK_TRUE,
                            UINT64_MAX) == VK_SUCCESS && tracked)
            fence_in_use_[i] = 0;
    }
}

void Renderer::applyPendingTextureAll() {
    for (size_t i = 0; i < desc_sets_.size(); i++) {
        for (uint32_t s = 0; s < kTranslatedImageSlots; s++) {
            if (!pending_tex_view_[s])
                continue;
            applyTextureBinding(desc_sets_[i], pending_tex_view_[s], pending_tex_sampler_[s], s);
            if (i < slot_tex_views_.size()) {
                slot_tex_views_[i][s] = pending_tex_view_[s];
                slot_tex_samplers_[i][s] = pending_tex_sampler_[s];
            }
        }
    }
}

void Renderer::writeConstantBinding() {
    for (size_t i = 0; i < desc_sets_.size(); i++) {
        if (i >= translated_ubos_.size() || i >= translated_ps_ubos_.size())
            break;
        if (!translated_ubos_[i].buffer || !translated_ps_ubos_[i].buffer)
            continue;
        VkDescriptorBufferInfo vs_info = {};
        vs_info.buffer = translated_ubos_[i].buffer;
        vs_info.offset = 0;
        vs_info.range = kTranslatedConstantDwords * 4u;
        VkDescriptorBufferInfo ps_info = {};
        ps_info.buffer = translated_ps_ubos_[i].buffer;
        ps_info.offset = 0;
        ps_info.range = kTranslatedConstantDwords * 4u;
        VkWriteDescriptorSet writes[2] = {};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = desc_sets_[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = &vs_info;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = desc_sets_[i];
        writes[1].dstBinding = 2;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[1].pBufferInfo = &ps_info;
        vkUpdateDescriptorSets(config_.device, 2, writes, 0, nullptr);
    }
}

/* shadPS4 renderer_vulkan/liverpool_to_vk.cpp:331-417: the guest S# clamp,
 * filter and mip enums map to these Vulkan sampler states. */
static VkSamplerAddressMode guestAddressMode(uint32_t mode) {
    switch (mode) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 3:
        case 5: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        case 4:
        case 6: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static VkFilter guestFilter(uint32_t filter) {
    return filter == 0u || filter == 2u ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

static VkSampler createGuestSampler(VkDevice device, const GuestSamplerDescriptor& s) {
    VkSamplerCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = guestFilter(s.mag_filter);
    info.minFilter = guestFilter(s.min_filter);
    info.addressModeU = guestAddressMode(s.clamp_x);
    info.addressModeV = guestAddressMode(s.clamp_y);
    info.addressModeW = guestAddressMode(s.clamp_z);
    info.mipmapMode = s.mip_filter == 2u ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                         : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.minLod = static_cast<float>(s.min_lod) / 256.0f;
    info.maxLod = s.mip_filter == 0u ? 0.0f : static_cast<float>(s.max_lod) / 256.0f;
    static constexpr float aniso[] = {1.0f, 2.0f, 4.0f, 8.0f, 16.0f};
    info.anisotropyEnable = s.max_aniso > 0u ? VK_TRUE : VK_FALSE;
    info.maxAnisotropy = aniso[s.max_aniso <= 4u ? s.max_aniso : 0u];
    info.compareEnable = VK_FALSE;
    info.compareOp = VK_COMPARE_OP_ALWAYS;
    switch (s.border_color) {
        case 0: info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK; break;
        case 2: info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE; break;
        case 1:
        case 3: /* custom border colour table is not resolved yet */
        default: info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; break;
    }
    VkSampler sampler = VK_NULL_HANDLE;
    if (vkCreateSampler(device, &info, nullptr, &sampler) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return sampler;
}

bool Renderer::bindTexture(const void* rgba, uint32_t width, uint32_t height,
                           char* err, size_t err_len,
                           const GuestSamplerDescriptor* sampler) {
    return bindTextureFormat(rgba, static_cast<size_t>(width) * height * 4u, width, height,
                             VK_FORMAT_R8G8B8A8_UNORM, err, err_len, sampler);
}

bool Renderer::bindTextureFormat(const void* data, size_t bytes, uint32_t width, uint32_t height,
                                 VkFormat format, char* err, size_t err_len,
                                 const GuestSamplerDescriptor* sampler) {
    if (!data || bytes == 0 || width == 0 || height == 0) {
        snprintf(err, err ? err_len : 0, "Empty texture");
        return false;
    }
    VkFormatProperties props = {};
    vkGetPhysicalDeviceFormatProperties(config_.physical_device, format, &props);
    if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        snprintf(err, err ? err_len : 0,
                 "Vulkan format %d is not sampleable with optimal tiling on this device", (int)format);
        return false;
    }
    VulkanImage new_image = createImage(width, height, format,
                                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!new_image.image || !new_image.view || !new_image.sampler) {
        destroyImage(new_image);
        snprintf(err, err ? err_len : 0, "Texture image creation failed");
        return false;
    }
    VkSampler guest_sampler = VK_NULL_HANDLE;
    if (sampler) {
        guest_sampler = getOrCreateGuestSampler(*sampler);
        if (!guest_sampler) {
            destroyImage(new_image);
            snprintf(err, err ? err_len : 0, "Guest sampler creation failed");
            return false;
        }
    }
    updateImageFromGuest(new_image, static_cast<const uint8_t*>(data), 0, bytes);
    /* The guest re-uploads the same 2048x2048 atlas repeatedly while the title runs. Keeping
     * every upload alive exhausted the 6 GB Vega VRAM after a few hundred flips (amdgpu
     * command-submission ENOMEM at flip ~500, measured 2026-12-15). Wait for both draw slots,
     * release the previous bound image, and force the descriptor sets to latch the new view. */
    if (bound_image_.image) {
        waitAllDrawSlots();
        destroyImage(bound_image_);
        for (size_t i = 0; i < slot_tex_views_.size(); i++) {
            slot_tex_views_[i].fill(VK_NULL_HANDLE);
            slot_tex_samplers_[i].fill(VK_NULL_HANDLE);
        }
    }
    bound_image_ = new_image;
    bound_target_addr_ = 0;
    queueTextureBinding(bound_image_.view, sampler ? guest_sampler : bound_image_.sampler);
    stats_.descriptor_sets_updated++;
    return true;
}

bool Renderer::bindCachedTexture(uint64_t key, const void* data, size_t bytes, uint32_t width,
                                 uint32_t height, VkFormat format, char* err, size_t err_len,
                                 const GuestSamplerDescriptor* sampler, uint32_t texture_slot) {
    if (!key || !width || !height) {
        snprintf(err, err ? err_len : 0, "Invalid cached texture key or extent");
        return false;
    }
    VkSampler guest_sampler = VK_NULL_HANDLE;
    if (sampler) {
        guest_sampler = getOrCreateGuestSampler(*sampler);
        if (!guest_sampler) {
            snprintf(err, err ? err_len : 0, "Guest sampler creation failed");
            return false;
        }
    }
    auto hit = cached_textures_.find(key);
    if (hit != cached_textures_.end()) {
        hit->second.last_use = ++texture_use_clock_;
        bound_target_addr_ = 0;
        queueTextureBinding(hit->second.image.view,
                            sampler ? guest_sampler : hit->second.image.sampler, texture_slot);
        stats_.descriptor_sets_updated++;
        return true;
    }
    if (!data || bytes == 0) {
        snprintf(err, err ? err_len : 0, "Empty texture");
        return false;
    }
    VkFormatProperties props = {};
    vkGetPhysicalDeviceFormatProperties(config_.physical_device, format, &props);
    if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        snprintf(err, err ? err_len : 0,
                 "Vulkan format %d is not sampleable with optimal tiling on this device", (int)format);
        return false;
    }
    VulkanImage image = createImage(width, height, format,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!image.image || !image.view || !image.sampler) {
        destroyImage(image);
        snprintf(err, err ? err_len : 0, "Texture image creation failed");
        return false;
    }
    updateImageFromGuest(image, static_cast<const uint8_t*>(data), 0, bytes);
    /* Bound the cache so repeatedly changing textures cannot exhaust VRAM. The tutorial's BC3
     * working set exceeded the old 8-entry bound (measured (pl): 2,085 cache misses in 125 s).
     * Both the entry count and the uploaded-image bytes are bounded; the least recently used
     * entry is destroyed first. */
    constexpr size_t kMaxCachedTextures = 64u;
    constexpr size_t kMaxCachedTextureBytes = 512ull << 20;
    size_t cached_bytes = 0;
    for (const auto& kv : cached_textures_)
        cached_bytes += kv.second.bytes;
    while (!cached_textures_.empty() &&
           (cached_textures_.size() >= kMaxCachedTextures ||
            cached_bytes + bytes > kMaxCachedTextureBytes)) {
        auto oldest = cached_textures_.begin();
        for (auto it = cached_textures_.begin(); it != cached_textures_.end(); ++it)
            if (it->second.last_use < oldest->second.last_use)
                oldest = it;
        cached_bytes -= oldest->second.bytes;
        destroyImage(oldest->second.image);
        cached_textures_.erase(oldest);
    }
    CachedTexture entry;
    entry.image = image;
    entry.bytes = bytes;
    entry.last_use = ++texture_use_clock_;
    cached_textures_.emplace(key, entry);
    bound_target_addr_ = 0;
    queueTextureBinding(image.view, sampler ? guest_sampler : image.sampler, texture_slot);
    stats_.descriptor_sets_updated++;
    return true;
}

VkSampler Renderer::getOrCreateGuestSampler(const GuestSamplerDescriptor& s) {
    uint64_t key = 1469598103934665603ull;
    auto mix = [&key](uint64_t v) {
        key ^= v;
        key *= 1099511628211ull;
    };
    for (uint32_t i = 0; i < 4u; i++)
        mix(s.raw[i]);
    mix(s.clamp_x);
    mix(s.clamp_y);
    mix(s.clamp_z);
    mix(s.max_aniso);
    mix(s.mag_filter);
    mix(s.min_filter);
    mix(s.mip_filter);
    mix(s.min_lod);
    mix(s.max_lod);
    mix(s.border_color);
    auto it = guest_sampler_cache_.find(key);
    if (it != guest_sampler_cache_.end())
        return it->second;
    VkSampler sampler = createGuestSampler(config_.device, s);
    if (sampler)
        guest_sampler_cache_.emplace(key, sampler);
    return sampler;
}

bool Renderer::hasRenderTarget(uint64_t gpu_addr) const {
    if (!gpu_addr)
        return false;
    auto it = render_targets_.find(gpu_addr);
    return it != render_targets_.end() && it->second.image.image != VK_NULL_HANDLE;
}

bool Renderer::bindTargetTexture(uint64_t gpu_addr, const GuestSamplerDescriptor* sampler,
                                 char* err, size_t err_len, uint32_t texture_slot) {
    auto it = render_targets_.find(gpu_addr);
    if (it == render_targets_.end() || !it->second.image.view) {
        snprintf(err, err ? err_len : 0, "no rendered target at 0x%llx",
                 (unsigned long long)gpu_addr);
        return false;
    }
    VkSampler guest_sampler = VK_NULL_HANDLE;
    if (sampler) {
        guest_sampler = getOrCreateGuestSampler(*sampler);
        if (!guest_sampler) {
            snprintf(err, err ? err_len : 0, "Guest sampler creation failed");
            return false;
        }
    }
    bound_target_addr_ = gpu_addr;
    queueTextureBinding(it->second.image.view,
                        sampler ? guest_sampler : it->second.image.sampler, texture_slot);
    stats_.descriptor_sets_updated++;
    return true;
}

bool Renderer::renderTargetInfo(uint64_t gpu_addr, RenderTargetInfo& out) const {
    if (!gpu_addr)
        return false;
    auto it = render_targets_.find(gpu_addr);
    if (it == render_targets_.end() || !it->second.image.image)
        return false;
    out.image = it->second.image.image;
    out.format = it->second.image.format;
    out.width = it->second.image.extent.width;
    out.height = it->second.image.extent.height;
    out.layout = it->second.image.layout;
    out.gpu_addr = gpu_addr;
    return true;
}

bool Renderer::lastRenderTarget(RenderTargetInfo& out) const {
    return renderTargetInfo(last_target_addr_, out);
}

void Renderer::setRenderTargetLayout(uint64_t gpu_addr, VkImageLayout layout) {
    auto it = render_targets_.find(gpu_addr);
    if (it != render_targets_.end())
        it->second.image.layout = layout;
}

void Renderer::dumpRecentDraws() const {
    fprintf(stderr, "[gpu] last %zu translated draw(s):\n", recent_draw_count_);
    const size_t n = recent_draws_.size();
    size_t at = (recent_draw_next_ + n - recent_draw_count_) % n;
    for (size_t i = 0; i < recent_draw_count_; i++) {
        const DrawSummary& d = recent_draws_[at];
        fprintf(stderr,
                "[gpu]   draw target 0x%llx sample 0x%llx blend %d prim %u indices %u viewport %s\n",
                (unsigned long long)d.target, (unsigned long long)d.sampled, d.blend ? 1 : 0,
                d.primitive, d.index_count, d.guest_viewport ? "guest" : "legacy");
        at = (at + 1) % n;
    }
}

// Upload a guest-surface's bytes into an image through a host-visible staging
// buffer. The guest pointer is already resolved, so gpu_addr is informational.
void Renderer::updateImageFromGuest(VulkanImage& image, const uint8_t* guest_memory,
                                    uint64_t gpu_addr, size_t bytes) {
    (void)gpu_addr;
    if (!image.image || !guest_memory || !image.extent.width || !image.extent.height)
        return;

    VkDeviceSize size = bytes ? (VkDeviceSize)bytes
                              : (VkDeviceSize)image.extent.width * image.extent.height * 4;
    VulkanBuffer staging = createBuffer(
        size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!staging.buffer || !staging.mapped) {
        destroyBuffer(staging);
        return;
    }
    updateBuffer(staging, guest_memory, size);
    copyBufferToImage(staging.buffer, image.image, image.extent.width, image.extent.height);
    destroyBuffer(staging);
}

void Renderer::recordDrawCommands(VkCommandBuffer cmd,
                                  const CommandProcessorState& cp_state,
                                  const PipelineKey& pipeline_key) {
    // Bind vertex buffers
    bindVertexBuffers(cmd, cp_state.pipeline);

    // Bind descriptor sets
    bindDescriptorSets(cmd, pipeline_cache_[pipeline_key], cp_state.pipeline);

    // Bind index buffer
    bindIndexBuffer(cmd, cp_state.pipeline);

    // Draw
    // vkCmdDrawIndexed(cmd, index_count, instance_count, 0, 0, 0);
}

void Renderer::bindVertexBuffers(VkCommandBuffer, const PipelineState&) {
    // Bind vertex buffer from pipeline state
}

void Renderer::bindDescriptorSets(VkCommandBuffer, const VulkanPipeline&,
                                  const PipelineState&) {
    // Update and bind descriptor set
}

void Renderer::bindIndexBuffer(VkCommandBuffer, const PipelineState&) {
    // Bind index buffer
}

} // namespace p2gpu
