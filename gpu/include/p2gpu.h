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

/* Resolves a GPU address from a submitted stream to host bytes, or NULL when nothing readable
 * covers it. This is the guest-ABI path: stream addresses are absolute GNM GPU addresses (V#/T#
 * bases, pointers), resolved by the caller's memory layer. */
typedef const uint8_t *(*p2_gpu_addr_resolver)(void *ctx, uint64_t gpu_addr, size_t len);

/* Submits a guest command buffer whose addresses are absolute GPU addresses. Returns 0 when the
 * stream decoded and recorded at least one draw, -1 otherwise (p2_gpu_last_error says why). */
int p2_gpu_submit_resolved(p2_gpu *gpu, const uint8_t *cmd_buffer, size_t cmd_bytes,
                           p2_gpu_addr_resolver resolve, void *ctx);

/* Marks the start/end of one guest GPU submission. Command buffers submitted between these
 * calls share one texture-validation epoch. Standalone submit calls still advance their own
 * epoch when no submission is open. */
int p2_gpu_begin_submission(p2_gpu *gpu);
int p2_gpu_end_submission(p2_gpu *gpu);

/* Presents the frame built by the last submissions. In headless mode there is no swapchain:
 * the frame is rendered into an offscreen image of the configured size instead. */
int p2_gpu_present(p2_gpu *gpu);

/* Windowed mode: acquires the next swapchain image and copies/blits the named translated
 * target `gpu_addr` (key CB_COLOR0_BASE << 8) into it, then presents it. Returns 0 when the
 * target was presented, -1 when no window exists, the target is missing, or presentation failed. */
int p2_gpu_present_target(p2_gpu *gpu, uint64_t gpu_addr);

/* Windowed mode: whether the user closed the window (close button or Escape). */
int p2_gpu_should_close(p2_gpu *gpu);

/* One vertex as the bootstrap pipeline reads it: NDC position then RGBA colour. */
typedef struct {
    float position[4];
    float colour[4];
} p2_gpu_vertex;

/* Headless: records and submits one indexed draw (vkCmdDrawIndexed) into the offscreen target,
 * using the bootstrap pass-through shaders, so the readback shows rasterized geometry. The
 * command processor does not drive this yet: guest draws reach the GPU after this path is proven. */
int p2_gpu_draw_indexed(p2_gpu *gpu, const p2_gpu_vertex *vertices, uint32_t vertex_count,
                        const uint16_t *indices, uint32_t index_count);

/* Copies the bootstrap shader module (stage 0 = vertex, 1 = fragment) so a caller can validate
 * it with spirv-val. Writes at most `capacity` words; returns the module's word count, or 0. */
size_t p2_gpu_shader_spirv(int stage, uint32_t *out, size_t capacity);

/* Headless only: copies the last rendered frame back to the host, top row first, in the
 * render target's own byte order (B8G8R8A8: blue first). `bytes` must be at least
 * width*height*4. Returns 0 on success. */
int p2_gpu_read_pixels(p2_gpu *gpu, void *out, size_t bytes);

/* Headless only: whether the translated backend has a named render target for `gpu_addr`
 * (the key is CB_COLOR0_BASE << 8), and its extent. Returns 0 when it exists, -1 otherwise. */
int p2_gpu_target_extent(p2_gpu *gpu, uint64_t gpu_addr, unsigned *w, unsigned *h);

/* Headless only: copies one named render target back to the host, top row first, in the
 * render target's own byte order (B8G8R8A8: blue first). `bytes` must be at least
 * width*height*4; `w` and `h` receive the target's extent. Returns 0 on success, -1 when
 * no such target exists or the buffer is too small. */
int p2_gpu_read_target(p2_gpu *gpu, uint64_t gpu_addr, void *out, size_t bytes,
                       unsigned *w, unsigned *h);

/* Timing deltas since the previous call: translated draws (wait for the ring fence, record,
 * submit, post-submit fence wait) and target readbacks (staging allocation, copy record,
 * submit+wait, host copy), all in milliseconds. Used by the flip cost probe. */
typedef struct {
    unsigned long draws;
    double draw_wait_ms;
    double draw_record_ms;
    double draw_submit_ms;
    double draw_fence_ms;
    unsigned long reads;
    double read_alloc_ms;
    double read_record_ms;
    double read_wait_ms;
    double read_copy_ms;
} p2_gpu_profile;
int p2_gpu_profile_take(p2_gpu *gpu, p2_gpu_profile *out);

/* Why the last call failed, or "" if it did not. */
const char *p2_gpu_last_error(p2_gpu *gpu);

/* Translation counters for a run: guest programs that became SPIR-V modules, and
 * instructions refused because their opcode/encoding is outside the supported set. */
uint64_t p2_gpu_translated_shader_count(void);
/* Modules reused from the cache: same program bytes, stage and layout shape, regardless of
 * the draw's constant values. */
uint64_t p2_gpu_translated_shader_cache_hits(void);
uint64_t p2_gpu_unsupported_opcode_count(void);
/* Copies the last translated module for a stage (0 = vertex, 1 = fragment), for spirv-val. */
size_t p2_gpu_last_translated_spirv(int stage, uint32_t *out, size_t capacity);

/* Version of the module, so a log line can name it. */
const char *p2gpu_version(void);

#ifdef __cplusplus
}
#endif

#endif /* P2GPU_H */
