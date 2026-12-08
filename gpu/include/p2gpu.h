/* The GPU side of the port: what libSceGnmDriver hands to the hardware, and
 * what a PC has to do instead.
 *
 * A PS4 draw is a PM4 command buffer plus GCN shader machine code. The port
 * decodes the commands, translates the shaders to SPIR-V and records Vulkan
 * commands that do the same work (docs/GRAPHICS.md). The interface below is the
 * boundary the HLE modules (libSceGnmDriver, libSceVideoOut) are written
 * against, so the runtime never touches Vulkan directly.
 */
#ifndef P2GPU_H
#define P2GPU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct p2_gpu p2_gpu;

typedef struct {
    const char *app_name;
    uint32_t width;
    uint32_t height;
    int validation;      /* enable Vulkan validation layers when available */
    int headless;        /* no swapchain: render offscreen (tests, CI) */
} p2_gpu_config;

/* Creates the device, swapchain and pipeline cache. NULL on failure, with a
 * message in err when err_len is non-zero. */
p2_gpu *p2_gpu_create(const p2_gpu_config *cfg, char *err, size_t err_len);
void p2_gpu_destroy(p2_gpu *gpu);

/* Submits a guest command buffer (GCN PM4) to the GPU. `dmem` is the guest
 * memory the command buffer references; it is read, never copied wholesale. */
int p2_gpu_submit(p2_gpu *gpu, const void *dmem, size_t dmem_size, uint64_t cmd_vaddr, size_t cmd_bytes);

/* Presents the frame built by the last submissions. */
int p2_gpu_present(p2_gpu *gpu);

/* Version of the module, so a log line can name it. */
const char *p2gpu_version(void);

#ifdef __cplusplus
}
#endif

#endif /* P2GPU_H */
