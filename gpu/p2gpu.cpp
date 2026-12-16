/* Main GPU module implementation: ties together command processor, shader
 * translator, renderer, and resource manager.
 *
 * This is a vendored derivative of shadPS4's video core.
 * Original copyright and license headers from shadPS4 are preserved in the
 * corresponding source files. */
#include "p2gpu.h"

#include "bootstrap_shaders.hpp"
#include "command_processor.hpp"
#include "gcn_decode.hpp"
#include "shader_translator.hpp"
#include "renderer.hpp"
#include "resources.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <chrono>
#include <vector>

#define P2_STR_(x) #x
#define P2_STR(x) P2_STR_(x)

namespace p2gpu {

// Internal GPU context
struct P2GpuContext {
    p2_gpu_config config;
    std::unique_ptr<CommandProcessor> cmd_processor;
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ResourceManager> resource_manager;
    RendererConfig renderer_config;
    bool initialized = false;
    std::mutex mutex;
    char last_error[256] = {0};

    /* Headless target: the frame is rendered into this image, and the readback below copies it
     * back to the host. Both are what a frame compare needs before any draw can be graded. */
    VulkanImage head_image;
    VkFramebuffer head_fb = VK_NULL_HANDLE;
    bool headless_target = false;
    bool guest_readback_done = false;

    /* Readback timing counters for the flip cost probe (see takeProfile). */
    unsigned long prof_reads = 0;
    double prof_read_alloc_ms = 0.0;
    double prof_read_record_ms = 0.0;
    double prof_read_wait_ms = 0.0;
    double prof_read_copy_ms = 0.0;

    void takeProfile(p2_gpu_profile* out) {
        if (!out)
            return;
        memset(out, 0, sizeof *out);
        if (renderer) {
            unsigned long draws = 0;
            renderer->takeDrawProfile(&draws, &out->draw_wait_ms, &out->draw_record_ms,
                                      &out->draw_submit_ms, &out->draw_fence_ms);
            out->draws = draws;
        }
        out->reads = prof_reads;
        out->read_alloc_ms = prof_read_alloc_ms;
        out->read_record_ms = prof_read_record_ms;
        out->read_wait_ms = prof_read_wait_ms;
        out->read_copy_ms = prof_read_copy_ms;
        prof_reads = 0;
        prof_read_alloc_ms = prof_read_record_ms = 0.0;
        prof_read_wait_ms = prof_read_copy_ms = 0.0;
    }

    /* Legacy flat-window addressing (p2_gpu_submit): addresses are offsets in dmem. */
    struct WindowCtx {
        const uint8_t* base;
        size_t size;
    };
    static const uint8_t* resolveWindow(void* p, uint64_t addr, size_t len) {
        const WindowCtx* w = static_cast<const WindowCtx*>(p);
        if (!w || !w->base || addr > w->size || len > w->size - addr)
            return nullptr;
        return w->base + addr;
    }

    P2GpuContext() = default;
    ~P2GpuContext() {
        if (initialized) {
            shutdown();
        }
    }

    bool initialize(const p2_gpu_config* cfg, char* err, size_t err_len) {
        std::lock_guard<std::mutex> lock(mutex);

        if (initialized) {
            snprintf(last_error, sizeof(last_error), "Already initialized");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        if (!cfg) {
            snprintf(last_error, sizeof(last_error), "Null config");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        config = *cfg;

        // Initialize Vulkan
        if (!initVulkan(err, err_len)) {
            return false;
        }

        // Create components
        cmd_processor = std::make_unique<CommandProcessor>();
        renderer = std::make_unique<Renderer>();
        resource_manager = std::make_unique<ResourceManager>(renderer.get());

        if (!renderer->initialize(renderer_config, err, err_len)) {
            snprintf(last_error, sizeof(last_error), "Renderer init failed: %s",
                     err ? err : "unknown");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            shutdown();
            return false;
        }

        if (!resource_manager->initialize(renderer.get())) {
            snprintf(last_error, sizeof(last_error), "Resource manager init failed");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            shutdown();
            return false;
        }

        /* Decoded draws and SET_RESOURCES are recorded through the renderer. */
        cmd_processor->setRenderer(renderer.get());

        if (config.headless && !createHeadlessTarget(err, err_len)) {
            shutdown();
            return false;
        }

        if (headless_target)
            cmd_processor->setGuestTextureDrawObserver(&P2GpuContext::onGuestTextureDraw, this);

        initialized = true;
        return true;
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex);

        releaseReadbackStaging();
        /* The framebuffer names the render pass Renderer owns, so it goes first. The image is
         * Renderer's too (createImage tracks it). */
        if (head_fb) {
            vkDestroyFramebuffer(renderer_config.device, head_fb, nullptr);
            head_fb = VK_NULL_HANDLE;
        }
        headless_target = false;
        if (resource_manager) {
            resource_manager->clearAllResources();
            resource_manager.reset();
        }
        if (cmd_processor && cmd_processor->texturedGuestDrawCount())
            fprintf(stderr, "[guest-texture] %llu translated draw(s) sampled a guest T#/S#\n",
                    (unsigned long long)cmd_processor->texturedGuestDrawCount());
        if (renderer) {
            const RendererStats& rs = renderer->getStats();
            if (rs.named_target_draws || rs.target_sampled_draws || rs.blended_draws)
                fprintf(stderr,
                        "[gpu] translated draws: %llu named-target, %llu sampling a rendered "
                        "target, %llu blended\n",
                        (unsigned long long)rs.named_target_draws,
                        (unsigned long long)rs.target_sampled_draws,
                        (unsigned long long)rs.blended_draws);
            renderer->shutdown();
            renderer.reset();
        }
        cmd_processor.reset();

        cleanupVulkan();
        initialized = false;
    }

    bool submit(const void* dmem, size_t dmem_size, uint64_t cmd_vaddr,
                size_t cmd_bytes) {
        std::lock_guard<std::mutex> lock(mutex);

        if (!initialized || !renderer || !cmd_processor) {
            snprintf(last_error, sizeof(last_error), "Not initialized");
            return false;
        }

        const uint8_t* guest_memory = static_cast<const uint8_t*>(dmem);

        /* The guest memory passed is the flat window; cmd_vaddr and every address in the
         * stream are offsets in it. */
        if (cmd_vaddr >= dmem_size) {
            snprintf(last_error, sizeof(last_error),
                     "Command buffer address 0x%llx outside memory range 0x%zx",
                     (unsigned long long)cmd_vaddr, dmem_size);
            return false;
        }

        const uint8_t* cmd_buffer = guest_memory + cmd_vaddr;
        if (cmd_vaddr + cmd_bytes > dmem_size) {
            snprintf(last_error, sizeof(last_error),
                     "Command buffer exceeds memory range");
            return false;
        }

        WindowCtx window{guest_memory, dmem_size};
        bool has_draws = cmd_processor->decodeAndExecute(
            cmd_buffer, cmd_bytes, cmd_vaddr, resolveWindow, &window,
            getCurrentCommandBuffer()
        );

        return has_draws;
    }

    /* Guest-ABI path: the command buffer's own addresses are absolute GPU addresses resolved
     * by the caller's memory layer (libSceGnmDriver's pools and heap). */
    bool submitResolved(const uint8_t* cmd_buffer, size_t cmd_bytes,
                        p2_gpu_addr_resolver resolve, void* resolve_ctx) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || !renderer || !cmd_processor) {
            snprintf(last_error, sizeof(last_error), "Not initialized");
            return false;
        }
        if (!cmd_buffer || !cmd_bytes || !resolve) {
            snprintf(last_error, sizeof(last_error), "Empty resolved submission");
            return false;
        }
        bool has_draws = cmd_processor->decodeAndExecute(
            cmd_buffer, cmd_bytes, 0, resolve, resolve_ctx, getCurrentCommandBuffer());
        if (!has_draws)
            snprintf(last_error, sizeof(last_error), "No draw in the submitted buffer");
        return has_draws;
    }

    bool beginSubmission() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || !cmd_processor)
            return false;
        cmd_processor->beginSubmission();
        return true;
    }

    bool endSubmission() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!cmd_processor)
            return false;
        cmd_processor->endSubmission();
        return true;
    }

    int present() {
        std::lock_guard<std::mutex> lock(mutex);

        if (!initialized || !renderer) {
            return -1;
        }

        if (config.headless)
            return renderHeadlessFrame() ? 0 : -1;

        VkResult result = renderer->present();
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Present failed: %d", result);
            return -1;
        }

        return 0;
    }

    const char* getLastError() const {
        return last_error;
    }

    bool drawIndexed(const p2_gpu_vertex* vertices, uint32_t vertex_count,
                     const uint16_t* indices, uint32_t index_count) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || !renderer || !headless_target) {
            snprintf(last_error, sizeof(last_error), "No initialized headless GPU");
            return false;
        }
        char err[128] = {0};
        /* p2_gpu_vertex carries position and colour only; the bootstrap pipeline also reads a
         * uv, so sample the default texture at its centre. */
        std::vector<Renderer::Vertex> verts(vertex_count);
        for (uint32_t i = 0; i < vertex_count; i++) {
            for (int k = 0; k < 4; k++) {
                verts[i].position[k] = vertices[i].position[k];
                verts[i].colour[k] = vertices[i].colour[k];
            }
            verts[i].uv[0] = 0.5f;
            verts[i].uv[1] = 0.5f;
        }
        if (!renderer->drawIndexed(verts.data(), vertex_count, indices, index_count, err,
                                   sizeof err)) {
            snprintf(last_error, sizeof(last_error), "%s", err[0] ? err : "draw failed");
            return false;
        }
        return true;
    }

    /* Headless only: the target of the last translated draw (the named target if that draw
     * rendered into one, else the headless target), top row first, B8G8R8A8. */
    bool readPixels(void* out, size_t bytes) {
        std::lock_guard<std::mutex> lock(mutex);
        return readPixelsLocked(out, bytes);
    }

    /* P2_GPU_GUEST_READBACK=<path>: once the first translated draw that sampled a
     * guest T#/S# has completed, copy the headless target and write it as a PPM.
     * The draw path has already waited its fence, so these are that draw's pixels. */
    static void onGuestTextureDraw(void* ctx) {
        static_cast<P2GpuContext*>(ctx)->captureGuestReadback();
    }
    void captureGuestReadback() {
        const char* path = getenv("P2_GPU_GUEST_READBACK");
        if (!path || !*path || guest_readback_done || !headless_target || !cmd_processor)
            return;
        static long want = -2;
        if (want == -2) {
            const char* at = getenv("P2_GPU_GUEST_READBACK_AT");
            want = (at && *at) ? strtol(at, nullptr, 0) : 0;
        }
        const uint64_t count = cmd_processor->texturedGuestDrawCount();
        if (want > 0) {
            if (count != static_cast<uint64_t>(want))
                return;
        } else if (!cmd_processor->guestTextureSourceNonBlack()) {
            return;
        }
        guest_readback_done = true;
        const size_t need = static_cast<size_t>(head_image.extent.width) *
                            head_image.extent.height * 4u;
        std::vector<uint8_t> px(need);
        if (!readPixelsLocked(px.data(), px.size())) {
            fprintf(stderr, "[guest-readback] %s\n", last_error);
            return;
        }
        FILE* f = fopen(path, "wb");
        if (!f) {
            fprintf(stderr, "[guest-readback] cannot write %s\n", path);
            return;
        }
        fprintf(f, "P6\n%u %u\n255\n", head_image.extent.width, head_image.extent.height);
        for (size_t i = 0; i < need; i += 4u) {
            const uint8_t rgb[3] = {px[i + 2u], px[i + 1u], px[i + 0u]};
            fwrite(rgb, 1, sizeof rgb, f);
        }
        fclose(f);
        fprintf(stderr, "[guest-readback] first textured guest draw -> %s (%ux%u)\n", path,
                head_image.extent.width, head_image.extent.height);
    }

    /* Copies one named render target (key = CB_COLOR0_BASE << 8) to host bytes. Called by the
     * presenter: when the guest flips a surface the translated path rendered into, the
     * registered buffer is filled from this target instead of the software composed page. */
    bool readTargetPixels(uint64_t gpu_addr, void* out, size_t bytes, unsigned* w, unsigned* h) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || !renderer || !headless_target) {
            snprintf(last_error, sizeof(last_error), "No headless target to read");
            return false;
        }
        Renderer::RenderTargetInfo info;
        if (!renderer->renderTargetInfo(gpu_addr, info)) {
            snprintf(last_error, sizeof(last_error), "No translated target at 0x%llx",
                     (unsigned long long)gpu_addr);
            return false;
        }
        if (!readImageLocked(info.image, info.layout, info.width, info.height, info.gpu_addr,
                             out, bytes))
            return false;
        if (w)
            *w = info.width;
        if (h)
            *h = info.height;
        return true;
    }

    /* Whether a named render target exists and its extent; no readback, so the presenter can
     * decide before allocating or copying. */
    bool targetExtent(uint64_t gpu_addr, unsigned* w, unsigned* h) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || !renderer)
            return false;
        Renderer::RenderTargetInfo info;
        if (!renderer->renderTargetInfo(gpu_addr, info))
            return false;
        if (w)
            *w = info.width;
        if (h)
            *h = info.height;
        return true;
    }

    /* Caller holds mutex.  The guest-texture observer runs inside decodeAndExecute,
     * which already holds it, so the copy cannot take the lock a second time. */
    bool readPixelsLocked(void* out, size_t bytes) {
        if (!initialized || !renderer || !headless_target) {
            snprintf(last_error, sizeof(last_error), "No headless target to read");
            return false;
        }
        /* The last translated draw's target is the picture the guest's own chain last wrote;
         * when that draw was not a named target, the headless target is the frame. */
        Renderer::RenderTargetInfo named_target;
        const bool have_named = renderer->lastRenderTarget(named_target);
        const VkImage src_image = have_named ? named_target.image : head_image.image;
        const VkImageLayout src_layout = have_named ? named_target.layout
                                                    : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const uint32_t src_width = have_named ? named_target.width : head_image.extent.width;
        const uint32_t src_height = have_named ? named_target.height : head_image.extent.height;
        if (have_named) {
            const RendererStats& rs = renderer->getStats();
            fprintf(stderr,
                    "[gpu] readback reads named target 0x%llx: %llu named-target draw(s), "
                    "%llu sampling a rendered target, %llu blended\n",
                    (unsigned long long)named_target.gpu_addr,
                    (unsigned long long)rs.named_target_draws,
                    (unsigned long long)rs.target_sampled_draws,
                    (unsigned long long)rs.blended_draws);
            if (getenv("P2_GPU_DRAW_TRACE"))
                renderer->dumpRecentDraws();
        }
        return readImageLocked(src_image, src_layout, src_width, src_height,
                               have_named ? named_target.gpu_addr : 0, out, bytes);
    }

    /* Persistent readback staging: one host-visible buffer, mapped once and reused across
     * flips. Prefers HOST_CACHED memory so the host read of the 8 MB frame is a cached copy
     * instead of an uncached BAR read ((ox) measured 66-77 ms for the uncached copy). It is
     * reallocated only when a larger target is read. */
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void* readback_mapped = nullptr;
    VkDeviceSize readback_size = 0;
    VkCommandBuffer readback_cmd = VK_NULL_HANDLE;
    VkFence readback_fence = VK_NULL_HANDLE;

    void releaseReadbackStaging() {
        if (!renderer_config.device)
            return;
        if (readback_buffer) {
            if (readback_mapped)
                vkUnmapMemory(renderer_config.device, readback_memory);
            vkDestroyBuffer(renderer_config.device, readback_buffer, nullptr);
        }
        if (readback_memory)
            vkFreeMemory(renderer_config.device, readback_memory, nullptr);
        if (readback_fence)
            vkDestroyFence(renderer_config.device, readback_fence, nullptr);
        if (readback_cmd && renderer_config.command_pool)
            vkFreeCommandBuffers(renderer_config.device, renderer_config.command_pool, 1,
                                 &readback_cmd);
        readback_buffer = VK_NULL_HANDLE;
        readback_memory = VK_NULL_HANDLE;
        readback_mapped = nullptr;
        readback_cmd = VK_NULL_HANDLE;
        readback_fence = VK_NULL_HANDLE;
        readback_size = 0;
    }

    bool ensureReadbackStaging(VkDeviceSize need) {
        if (readback_buffer && readback_size >= need && readback_mapped && readback_cmd &&
            readback_fence)
            return true;
        releaseReadbackStaging();
        VkCommandBufferAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = renderer_config.command_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(renderer_config.device, &ai, &readback_cmd) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback command buffer allocate failed");
            releaseReadbackStaging();
            return false;
        }
        VkFenceCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(renderer_config.device, &fi, nullptr, &readback_fence) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback fence create failed");
            releaseReadbackStaging();
            return false;
        }
        VkBufferCreateInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = need;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(renderer_config.device, &bi, nullptr, &readback_buffer) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback buffer create failed");
            releaseReadbackStaging();
            return false;
        }
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(renderer_config.device, readback_buffer, &req);
        VkPhysicalDeviceMemoryProperties props;
        vkGetPhysicalDeviceMemoryProperties(renderer_config.physical_device, &props);
        const VkMemoryPropertyFlags base =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = UINT32_MAX;
        int best = -1;
        for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
            if (!(req.memoryTypeBits & (1u << i)))
                continue;
            const VkMemoryPropertyFlags f = props.memoryTypes[i].propertyFlags;
            if ((f & base) != base)
                continue;
            const int score = (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 2 : 1;
            if (score > best) {
                best = score;
                type = i;
            }
        }
        if (type == UINT32_MAX) {
            snprintf(last_error, sizeof(last_error), "No host-visible coherent memory type");
            releaseReadbackStaging();
            return false;
        }
        VkMemoryAllocateInfo alloc_info = {};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = req.size;
        alloc_info.memoryTypeIndex = type;
        if (vkAllocateMemory(renderer_config.device, &alloc_info, nullptr, &readback_memory) !=
            VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback memory allocate failed");
            releaseReadbackStaging();
            return false;
        }
        if (vkBindBufferMemory(renderer_config.device, readback_buffer, readback_memory, 0) !=
            VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback memory bind failed");
            releaseReadbackStaging();
            return false;
        }
        if (vkMapMemory(renderer_config.device, readback_memory, 0, need, 0,
                        &readback_mapped) != VK_SUCCESS ||
            !readback_mapped) {
            snprintf(last_error, sizeof(last_error), "Readback memory map failed");
            releaseReadbackStaging();
            return false;
        }
        readback_size = need;
        return true;
    }

    /* Copies `src_image` (in `src_layout`, width x height) to host memory, top row first,
     * B8G8R8A8. A named target's recorded layout moves to TRANSFER_SRC_OPTIMAL so the next
     * translated draw transitions it back to a colour attachment. Uses the persistent staging
     * buffer/command buffer/fence: no per-flip allocation, and only the final fence wait keeps
     * the host read ordered after the GPU copy. */
    bool readImageLocked(VkImage src_image, VkImageLayout src_layout, uint32_t width,
                         uint32_t height, uint64_t layout_addr, void* out, size_t bytes) {
        const VkDeviceSize need = (VkDeviceSize)width * height * 4u;
        if (!out || bytes < need) {
            snprintf(last_error, sizeof(last_error), "Readback buffer is %zu bytes, need %llu",
                     bytes, (unsigned long long)need);
            return false;
        }
        const auto now = []() {
            return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        };
        const double t_alloc0 = now();
        if (!ensureReadbackStaging(need))
            return false;
        const double t_alloc1 = now();
        prof_read_alloc_ms += t_alloc1 - t_alloc0;

        VkCommandBuffer cmd = readback_cmd;
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin_info = {};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback command buffer begin failed");
            return false;
        }
        VkImageMemoryBarrier barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = src_layout;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = src_image;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

        VkBufferImageCopy region = {};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback_buffer, 1, &region);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Readback command buffer end failed");
            return false;
        }
        const double t_rec1 = now();
        prof_read_record_ms += t_rec1 - t_alloc1;

        vkResetFences(renderer_config.device, 1, &readback_fence);
        VkSubmitInfo submit_info = {};
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        VkResult result = vkQueueSubmit(renderer_config.graphics_queue, 1, &submit_info,
                                        readback_fence);
        if (result == VK_SUCCESS)
            result = vkWaitForFences(renderer_config.device, 1, &readback_fence, VK_TRUE,
                                     UINT64_MAX);
        const double t_wait1 = now();
        prof_read_wait_ms += t_wait1 - t_rec1;
        if (result == VK_SUCCESS && layout_addr)
            renderer->setRenderTargetLayout(layout_addr,
                                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

        if (result == VK_SUCCESS && readback_mapped)
            memcpy(out, readback_mapped, (size_t)need);
        else
            snprintf(last_error, sizeof(last_error), "Readback submit failed: %d", result);
        const double t_copy1 = now();
        prof_read_copy_ms += t_copy1 - t_wait1;
        prof_reads++;
        return result == VK_SUCCESS;
    }

private:
    /* Offscreen target for headless runs: a colour attachment the readback can copy out. */
    bool createHeadlessTarget(char* err, size_t err_len) {
        const VkExtent2D extent = renderer_config.swapchain_extent;
        head_image = renderer->createImage(extent.width, extent.height,
                                           renderer_config.swapchain_format,
                                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!head_image.image || !head_image.view) {
            snprintf(last_error, sizeof(last_error), "Headless image create failed");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }
        VkFramebufferCreateInfo fb_info = {};
        fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_info.renderPass = renderer->config().render_pass;
        fb_info.attachmentCount = 1;
        fb_info.pAttachments = &head_image.view;
        fb_info.width = extent.width;
        fb_info.height = extent.height;
        fb_info.layers = 1;
        if (vkCreateFramebuffer(renderer_config.device, &fb_info, nullptr, &head_fb) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Headless framebuffer create failed");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }
        renderer->setHeadlessTarget(head_fb);
        headless_target = true;
        return true;
    }

    VkCommandBuffer beginOneTime() {
        VkCommandBufferAllocateInfo alloc_info = {};
        alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc_info.commandPool = renderer_config.command_pool;
        alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc_info.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(renderer_config.device, &alloc_info, &cmd);
        VkCommandBufferBeginInfo begin_info = {};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin_info);
        return cmd;
    }

    VkResult endOneTime(VkCommandBuffer cmd) {
        vkEndCommandBuffer(cmd);
        VkFenceCreateInfo fence_info = {};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = VK_NULL_HANDLE;
        vkCreateFence(renderer_config.device, &fence_info, nullptr, &fence);
        VkSubmitInfo submit_info = {};
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        VkResult result = vkQueueSubmit(renderer_config.graphics_queue, 1, &submit_info, fence);
        if (result == VK_SUCCESS)
            result = vkWaitForFences(renderer_config.device, 1, &fence, VK_TRUE, UINT64_MAX);
        vkDestroyFence(renderer_config.device, fence, nullptr);
        vkFreeCommandBuffers(renderer_config.device, renderer_config.command_pool, 1, &cmd);
        return result;
    }

    /* A headless frame: clear the offscreen target. Draws are recorded by the command processor
     * once it lifts them; until then a clear is the only frame this path can honestly claim. */
    bool renderHeadlessFrame() {
        const size_t frame = renderer_config.current_frame;
        VkCommandBuffer cmd = renderer_config.command_buffers[frame];
        VkFence fence = renderer_config.in_flight_fences[frame];
        if (vkWaitForFences(renderer_config.device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Frame fence wait failed");
            return false;
        }
        vkResetFences(renderer_config.device, 1, &fence);
        vkResetCommandBuffer(cmd, 0);

        VkCommandBufferBeginInfo begin_info = {};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Command buffer begin failed");
            return false;
        }

        VkClearValue clear = {};
        clear.color.float32[0] = 0.1f;
        clear.color.float32[1] = 0.2f;
        clear.color.float32[2] = 0.3f;
        clear.color.float32[3] = 1.0f;

        VkRenderPassBeginInfo rp_info = {};
        rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp_info.renderPass = renderer->config().render_pass;
        rp_info.framebuffer = head_fb;
        rp_info.renderArea.extent = renderer_config.swapchain_extent;
        rp_info.clearValueCount = 1;
        rp_info.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rp_info, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport = {};
        viewport.width = (float)renderer_config.swapchain_extent.width;
        viewport.height = (float)renderer_config.swapchain_extent.height;
        viewport.maxDepth = 1.0f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        VkRect2D scissor = {};
        scissor.extent = renderer_config.swapchain_extent;
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdEndRenderPass(cmd);

        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Command buffer end failed");
            return false;
        }
        VkSubmitInfo submit_info = {};
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        if (vkQueueSubmit(renderer_config.graphics_queue, 1, &submit_info, fence) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Headless frame submit failed");
            return false;
        }
        if (vkWaitForFences(renderer_config.device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error), "Headless frame fence wait failed");
            return false;
        }
        renderer_config.current_frame =
            (renderer_config.current_frame + 1) % renderer_config.max_frames_in_flight;
        return true;
    }

    bool initVulkan(char* err, size_t err_len) {
        renderer_config.swapchain_extent.width = config.width ? config.width : 1920;
        renderer_config.swapchain_extent.height = config.height ? config.height : 1080;

        // Create Vulkan instance
        VkApplicationInfo app_info = {};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = config.app_name ? config.app_name : "Peggle 2";
        app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        app_info.pEngineName = "Symphony";
        app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
        app_info.apiVersion = VK_API_VERSION_1_3;

        std::vector<const char*> extensions = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            #ifdef VK_USE_PLATFORM_XLIB_KHR
            VK_KHR_XLIB_SURFACE_EXTENSION_NAME,
            #endif
            #ifdef VK_USE_PLATFORM_XCB_KHR
            VK_KHR_XCB_SURFACE_EXTENSION_NAME,
            #endif
            #ifdef VK_USE_PLATFORM_WAYLAND_KHR
            VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
            #endif
            #ifdef VK_USE_PLATFORM_WIN32_KHR
            VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
            #endif
        };

        std::vector<const char*> layers;
        if (config.validation) {
            layers.push_back("VK_LAYER_KHRONOS_validation");
        }

        VkInstanceCreateInfo instance_info = {};
        instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instance_info.pApplicationInfo = &app_info;
        instance_info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        instance_info.ppEnabledExtensionNames = extensions.data();
        instance_info.enabledLayerCount = static_cast<uint32_t>(layers.size());
        instance_info.ppEnabledLayerNames = layers.data();

        VkResult result = vkCreateInstance(&instance_info, nullptr, &renderer_config.instance);
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error),
                     "Failed to create Vulkan instance: %d", result);
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        // Pick physical device
        uint32_t device_count = 0;
        vkEnumeratePhysicalDevices(renderer_config.instance, &device_count, nullptr);
        if (device_count == 0) {
            snprintf(last_error, sizeof(last_error), "No Vulkan physical devices found");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        std::vector<VkPhysicalDevice> devices(device_count);
        vkEnumeratePhysicalDevices(renderer_config.instance, &device_count, devices.data());

        // Select first discrete GPU, fallback to first
        for (auto dev : devices) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(dev, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                renderer_config.physical_device = dev;
                break;
            }
        }
        if (!renderer_config.physical_device) {
            renderer_config.physical_device = devices[0];
        }

        // Find queue families
        uint32_t queue_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(renderer_config.physical_device,
                                                 &queue_count, nullptr);
        std::vector<VkQueueFamilyProperties> queue_props(queue_count);
        vkGetPhysicalDeviceQueueFamilyProperties(renderer_config.physical_device,
                                                 &queue_count, queue_props.data());

        bool found_graphics = false;
        for (uint32_t i = 0; i < queue_count; i++) {
            if (queue_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                renderer_config.graphics_queue_family = i;
                found_graphics = true;
            }
            // Present support checked later with surface
        }

        if (!found_graphics) {
            snprintf(last_error, sizeof(last_error), "No graphics queue family found");
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        // For headless mode, we don't need a surface
        if (config.headless) {
            renderer_config.present_queue_family = renderer_config.graphics_queue_family;
        } else {
            // TODO: Create surface for window system
            // For now, use graphics queue for present
            renderer_config.present_queue_family = renderer_config.graphics_queue_family;
        }

        // Create logical device
        float queue_priority = 1.0f;
        std::vector<VkDeviceQueueCreateInfo> queue_infos;
        std::vector<uint32_t> unique_families = {
            renderer_config.graphics_queue_family,
            renderer_config.present_queue_family
        };
        // Deduplicate
        if (renderer_config.graphics_queue_family == renderer_config.present_queue_family) {
            unique_families.pop_back();
        }

        for (uint32_t fam : unique_families) {
            VkDeviceQueueCreateInfo qinfo = {};
            qinfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            qinfo.queueFamilyIndex = fam;
            qinfo.queueCount = 1;
            qinfo.pQueuePriorities = &queue_priority;
            queue_infos.push_back(qinfo);
        }

        VkPhysicalDeviceFeatures device_features = {};
        device_features.samplerAnisotropy = VK_TRUE;
        device_features.fillModeNonSolid = VK_TRUE;

        std::vector<const char*> device_extensions = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        };

        VkDeviceCreateInfo device_info = {};
        device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        device_info.queueCreateInfoCount = static_cast<uint32_t>(queue_infos.size());
        device_info.pQueueCreateInfos = queue_infos.data();
        device_info.pEnabledFeatures = &device_features;
        device_info.enabledExtensionCount = static_cast<uint32_t>(device_extensions.size());
        device_info.ppEnabledExtensionNames = device_extensions.data();
        device_info.enabledLayerCount = static_cast<uint32_t>(layers.size());
        device_info.ppEnabledLayerNames = layers.data();

        result = vkCreateDevice(renderer_config.physical_device, &device_info,
                                nullptr, &renderer_config.device);
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error),
                     "Failed to create Vulkan device: %d", result);
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        // Get queues
        vkGetDeviceQueue(renderer_config.device, renderer_config.graphics_queue_family,
                         0, &renderer_config.graphics_queue);
        vkGetDeviceQueue(renderer_config.device, renderer_config.present_queue_family,
                         0, &renderer_config.present_queue);

        // Create command pool
        VkCommandPoolCreateInfo pool_info = {};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.queueFamilyIndex = renderer_config.graphics_queue_family;
        pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

        result = vkCreateCommandPool(renderer_config.device, &pool_info, nullptr,
                                     &renderer_config.command_pool);
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error),
                     "Failed to create command pool: %d", result);
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        // Allocate command buffers
        renderer_config.command_buffers.resize(renderer_config.max_frames_in_flight);
        VkCommandBufferAllocateInfo alloc_info = {};
        alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc_info.commandPool = renderer_config.command_pool;
        alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc_info.commandBufferCount = static_cast<uint32_t>(renderer_config.command_buffers.size());

        result = vkAllocateCommandBuffers(renderer_config.device, &alloc_info,
                                          renderer_config.command_buffers.data());
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error),
                     "Failed to allocate command buffers: %d", result);
            if (err && err_len) strncpy(err, last_error, err_len - 1);
            return false;
        }

        // Create sync objects
        renderer_config.image_available_semaphores.resize(renderer_config.max_frames_in_flight);
        renderer_config.render_finished_semaphores.resize(renderer_config.max_frames_in_flight);
        renderer_config.in_flight_fences.resize(renderer_config.max_frames_in_flight);

        VkSemaphoreCreateInfo sem_info = {};
        sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

        VkFenceCreateInfo fence_info = {};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;

        for (size_t i = 0; i < renderer_config.max_frames_in_flight; i++) {
            result = vkCreateSemaphore(renderer_config.device, &sem_info, nullptr,
                                       &renderer_config.image_available_semaphores[i]);
            if (result != VK_SUCCESS) { return false; }

            result = vkCreateSemaphore(renderer_config.device, &sem_info, nullptr,
                                       &renderer_config.render_finished_semaphores[i]);
            if (result != VK_SUCCESS) { return false; }

            result = vkCreateFence(renderer_config.device, &fence_info, nullptr,
                                   &renderer_config.in_flight_fences[i]);
            if (result != VK_SUCCESS) { return false; }
        }

        // Create swapchain if not headless
        if (!config.headless) {
            // TODO: Create surface and swapchain
            // For now, skip - headless mode only
            config.headless = true;
        }

        // Create render pass: Renderer::initialize creates it, and it reads this device's own
        // headless/swapchain state, so the pass ends in a layout that suits the target
        // (2026-12-14 (oi): the duplicate pass created here was destroyed twice).
        return true;
    }

    void cleanupVulkan() {
        if (renderer_config.device) {
            vkDeviceWaitIdle(renderer_config.device);

            // Cleanup sync objects
            for (size_t i = 0; i < renderer_config.max_frames_in_flight; i++) {
                if (renderer_config.image_available_semaphores[i]) {
                    vkDestroySemaphore(renderer_config.device,
                                       renderer_config.image_available_semaphores[i], nullptr);
                }
                if (renderer_config.render_finished_semaphores[i]) {
                    vkDestroySemaphore(renderer_config.device,
                                       renderer_config.render_finished_semaphores[i], nullptr);
                }
                if (renderer_config.in_flight_fences[i]) {
                    vkDestroyFence(renderer_config.device,
                                   renderer_config.in_flight_fences[i], nullptr);
                }
            }

            // Cleanup command pool
            if (renderer_config.command_pool) {
                vkDestroyCommandPool(renderer_config.device, renderer_config.command_pool, nullptr);
            }

            // Cleanup swapchain
            if (renderer_config.swapchain) {
                for (auto view : renderer_config.swapchain_image_views) {
                    vkDestroyImageView(renderer_config.device, view, nullptr);
                }
                vkDestroySwapchainKHR(renderer_config.device, renderer_config.swapchain, nullptr);
            }

            vkDestroyDevice(renderer_config.device, nullptr);
            renderer_config.device = VK_NULL_HANDLE;
        }

        if (renderer_config.instance) {
            if (renderer_config.debug_messenger) {
                // vkDestroyDebugUtilsMessengerEXT
            }
            vkDestroyInstance(renderer_config.instance, nullptr);
            renderer_config.instance = VK_NULL_HANDLE;
        }
    }

    /* The render pass is Renderer's: its final layout depends on whether the pass renders to a
     * swapchain or to the headless target, and Renderer::createRenderPass() decides that from
     * the config. A second pass created here was never used and was destroyed twice with the
     * renderer's (2026-12-14 (oi)). */
    VkRenderPass createRenderPassUnused() {
        VkAttachmentDescription color_attachment = {};
        color_attachment.format = renderer_config.swapchain_format;
        color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color_attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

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
        VkResult result = vkCreateRenderPass(renderer_config.device, &render_pass_info,
                                             nullptr, &render_pass);
        if (result != VK_SUCCESS) {
            snprintf(last_error, sizeof(last_error),
                     "Failed to create render pass: %d", result);
            return VK_NULL_HANDLE;
        }

        return render_pass;
    }

    VkCommandBuffer getCurrentCommandBuffer() {
        return renderer_config.command_buffers[renderer_config.current_frame];
    }
};

// Global context pointer (single GPU instance for now)
static P2GpuContext* g_context = nullptr;

} // namespace p2gpu

// C API implementation
extern "C" {

const char* p2gpu_version(void) {
#if defined(P2_HAVE_VULKAN)
    return "p2gpu 0.1.0 (Vulkan headers " P2_STR(VK_HEADER_VERSION) ")";
#else
    return "p2gpu 0.1.0 (built without Vulkan)";
#endif
}

p2_gpu* p2_gpu_create(const p2_gpu_config* cfg, char* err, size_t err_len) {
    if (!cfg) {
        if (err && err_len) snprintf(err, err_len, "Null config");
        return nullptr;
    }

    auto* ctx = new p2gpu::P2GpuContext();
    if (!ctx->initialize(cfg, err, err_len)) {
        delete ctx;
        return nullptr;
    }

    p2gpu::g_context = ctx;
    return reinterpret_cast<p2_gpu*>(ctx);
}

void p2_gpu_destroy(p2_gpu* gpu) {
    if (!gpu) return;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    if (ctx == p2gpu::g_context) {
        p2gpu::g_context = nullptr;
    }
    delete ctx;
}

int p2_gpu_submit(p2_gpu* gpu, const void* dmem, size_t dmem_size,
                  uint64_t cmd_vaddr, size_t cmd_bytes) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    bool result = ctx->submit(dmem, dmem_size, cmd_vaddr, cmd_bytes);
    return result ? 0 : -1;
}

int p2_gpu_submit_resolved(p2_gpu* gpu, const uint8_t* cmd_buffer, size_t cmd_bytes,
                           p2_gpu_addr_resolver resolve, void* ctx) {
    if (!gpu) return -1;

    auto* ctxgpu = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    bool result = ctxgpu->submitResolved(cmd_buffer, cmd_bytes, resolve, ctx);
    return result ? 0 : -1;
}

int p2_gpu_begin_submission(p2_gpu* gpu) {
    if (!gpu) return -1;
    auto* ctxgpu = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctxgpu->beginSubmission() ? 0 : -1;
}

int p2_gpu_end_submission(p2_gpu* gpu) {
    if (!gpu) return -1;
    auto* ctxgpu = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctxgpu->endSubmission() ? 0 : -1;
}

int p2_gpu_present(p2_gpu* gpu) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->present();
}

int p2_gpu_draw_indexed(p2_gpu* gpu, const p2_gpu_vertex* vertices, uint32_t vertex_count,
                        const uint16_t* indices, uint32_t index_count) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->drawIndexed(vertices, vertex_count, indices, index_count) ? 0 : -1;
}

size_t p2_gpu_shader_spirv(int stage, uint32_t* out, size_t capacity) {
    const std::vector<uint32_t> words = (stage == 0) ? p2gpu::buildBootstrapVertexShader()
                                                     : p2gpu::buildBootstrapFragmentShader();
    if (out && capacity > 0) {
        const size_t n = words.size() < capacity ? words.size() : capacity;
        for (size_t i = 0; i < n; i++)
            out[i] = words[i];
    }
    return words.size();
}

int p2_gpu_read_pixels(p2_gpu* gpu, void* out, size_t bytes) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->readPixels(out, bytes) ? 0 : -1;
}

int p2_gpu_target_extent(p2_gpu* gpu, uint64_t gpu_addr, unsigned* w, unsigned* h) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->targetExtent(gpu_addr, w, h) ? 0 : -1;
}

int p2_gpu_read_target(p2_gpu* gpu, uint64_t gpu_addr, void* out, size_t bytes,
                       unsigned* w, unsigned* h) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->readTargetPixels(gpu_addr, out, bytes, w, h) ? 0 : -1;
}

int p2_gpu_profile_take(p2_gpu* gpu, p2_gpu_profile* out) {
    if (!out)
        return -1;
    memset(out, 0, sizeof *out);
    if (!gpu)
        return -1;
    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    std::lock_guard<std::mutex> lock(ctx->mutex);
    if (!ctx->initialized)
        return -1;
    ctx->takeProfile(out);
    return 0;
}

const char* p2_gpu_last_error(p2_gpu* gpu) {
    if (!gpu) return "null GPU";

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->getLastError();
}

uint64_t p2_gpu_translated_shader_count(void) {
    return p2gpu::translatedShaderCount();
}

uint64_t p2_gpu_translated_shader_cache_hits(void) {
    return p2gpu::translatedShaderCacheHits();
}

uint64_t p2_gpu_unsupported_opcode_count(void) {
    return p2gpu::unsupportedOpcodeCount();
}

size_t p2_gpu_last_translated_spirv(int stage, uint32_t* out, size_t capacity) {
    const std::vector<uint32_t> words =
        p2gpu::lastTranslatedSpirv(stage == 0 ? p2gpu::GcnStage::Vertex : p2gpu::GcnStage::Fragment);
    if (out && capacity > 0) {
        const size_t n = words.size() < capacity ? words.size() : capacity;
        for (size_t i = 0; i < n; i++)
            out[i] = words[i];
    }
    return words.size();
}

} // extern "C"
