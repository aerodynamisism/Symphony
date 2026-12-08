/* Main GPU module implementation: ties together command processor, shader
 * translator, renderer, and resource manager.
 *
 * This is a vendored derivative of shadPS4's video core.
 * Original copyright and license headers from shadPS4 are preserved in the
 * corresponding source files. */
#include "p2gpu.h"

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

#define P2_STR_(x) #x
#define P2_STR(x) P2_STR_(x)

namespace p2gpu {

// Internal GPU context
struct P2GpuContext {
    p2_gpu_config config;
    std::unique_ptr<CommandProcessor> cmd_processor;
    std::unique_ptr<ShaderTranslator> shader_translator;
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ResourceManager> resource_manager;
    RendererConfig renderer_config;
    bool initialized = false;
    std::mutex mutex;
    char last_error[256] = {0};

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
        shader_translator = std::make_unique<ShaderTranslator>();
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

        initialized = true;
        return true;
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex);

        if (resource_manager) {
            resource_manager->clearAllResources();
            resource_manager.reset();
        }
        if (renderer) {
            renderer->shutdown();
            renderer.reset();
        }
        shader_translator.reset();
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
        const uint8_t* cmd_buffer = guest_memory + (cmd_vaddr - config.width); // Adjust based on mapping

        // The guest memory passed is the direct memory pool
        // cmd_vaddr is the GPU address within that pool
        // For now, assume dmem is the direct memory pool and cmd_vaddr is offset
        if (cmd_vaddr >= dmem_size) {
            snprintf(last_error, sizeof(last_error),
                     "Command buffer address 0x%llx outside memory range 0x%zx",
                     (unsigned long long)cmd_vaddr, dmem_size);
            return false;
        }

        cmd_buffer = guest_memory + cmd_vaddr;
        if (cmd_vaddr + cmd_bytes > dmem_size) {
            snprintf(last_error, sizeof(last_error),
                     "Command buffer exceeds memory range");
            return false;
        }

        // Decode and execute
        bool has_draws = cmd_processor->decodeAndExecute(
            cmd_buffer, cmd_bytes, cmd_vaddr, guest_memory, dmem_size,
            getCurrentCommandBuffer()
        );

        return has_draws;
    }

    int present() {
        std::lock_guard<std::mutex> lock(mutex);

        if (!initialized || !renderer) {
            return -1;
        }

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

private:
    bool initVulkan(char* err, size_t err_len) {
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

        // Create render pass
        renderer_config.render_pass = createRenderPass();
        if (!renderer_config.render_pass) {
            return false;
        }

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

            // Cleanup render pass
            if (renderer_config.render_pass) {
                vkDestroyRenderPass(renderer_config.device, renderer_config.render_pass, nullptr);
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

    VkRenderPass createRenderPass() {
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

int p2_gpu_present(p2_gpu* gpu) {
    if (!gpu) return -1;

    auto* ctx = reinterpret_cast<p2gpu::P2GpuContext*>(gpu);
    return ctx->present();
}

} // extern "C"
