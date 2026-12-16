/* Skeleton of the GPU module. Everything below is the contract, not the
 * renderer: the command processor, GCN decoder and shader translator are the
 * work described in docs/GRAPHICS.md. Keeping the stub honest matters more than
 * filling it in early — a renderer that silently drops submissions is worse
 * than one that says it is not implemented. */
#include "p2gpu.h"

#include <stdio.h>

#if defined(P2_HAVE_VULKAN)
#include <vulkan/vulkan.h>
#endif

#define P2_STR_(x) #x
#define P2_STR(x) P2_STR_(x)

const char *p2gpu_version(void)
{
#if defined(P2_HAVE_VULKAN)
    return "p2gpu 0.1.0 (Vulkan headers " P2_STR(VK_HEADER_VERSION) ")";
#else
    return "p2gpu 0.1.0 (built without Vulkan)";
#endif
}

p2_gpu *p2_gpu_create(const p2_gpu_config *cfg, char *err, size_t err_len)
{
    (void)cfg;
    if (err && err_len)
        snprintf(err, err_len, "renderer not implemented yet (docs/ROADMAP.md, phase G1)");
    return NULL;
}

void p2_gpu_destroy(p2_gpu *gpu)
{
    (void)gpu;
}

int p2_gpu_submit(p2_gpu *gpu, const void *dmem, size_t dmem_size, uint64_t cmd_vaddr, size_t cmd_bytes)
{
    (void)gpu;
    (void)dmem;
    (void)dmem_size;
    (void)cmd_vaddr;
    (void)cmd_bytes;
    return -1;
}

int p2_gpu_begin_submission(p2_gpu *gpu)
{
    (void)gpu;
    return -1;
}

int p2_gpu_end_submission(p2_gpu *gpu)
{
    (void)gpu;
    return -1;
}

int p2_gpu_present(p2_gpu *gpu)
{
    (void)gpu;
    return -1;
}
