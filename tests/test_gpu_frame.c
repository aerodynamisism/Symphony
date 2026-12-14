/* The vendored GPU module executes a frame and hands the pixels back.
 *
 * Until now gpu/ could not produce a frame at all: p2_gpu_create() built a device, but there was
 * no offscreen target in headless mode, the render pass ended in a present layout no non-swapchain
 * image can take, and p2_gpu_present() dereferenced a swapchain that was never created. So the
 * only thing this test can check is the smallest honest one: a clear colour the render pass wrote
 * comes back through the readback path. A frame of zeros fails, so a broken copy or a skipped
 * render pass does not pass by accident.
 *
 * A machine without a Vulkan device skips (exit 0 with a printed reason), because the GPU module
 * is optional; the point of the test is that the path works where a device exists.
 */
#include "p2gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 320u
#define H 200u
#define TOL 2

int main(void)
{
    p2_gpu_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.app_name = "p2gpu frame test";
    cfg.width = W;
    cfg.height = H;
    cfg.headless = 1;

    char err[256] = {0};
    p2_gpu *gpu = p2_gpu_create(&cfg, err, sizeof err);
    if (!gpu) {
        printf("SKIP: no Vulkan device here (%s)\n", err[0] ? err : "no message");
        return 0;
    }

    if (p2_gpu_present(gpu) != 0) {
        printf("FAIL: present: %s\n", p2_gpu_last_error(gpu));
        p2_gpu_destroy(gpu);
        return 1;
    }

    const size_t bytes = (size_t)W * H * 4u;
    unsigned char *px = malloc(bytes);
    if (!px) {
        printf("FAIL: out of memory\n");
        p2_gpu_destroy(gpu);
        return 1;
    }
    if (p2_gpu_read_pixels(gpu, px, bytes) != 0) {
        printf("FAIL: readback: %s\n", p2_gpu_last_error(gpu));
        free(px);
        p2_gpu_destroy(gpu);
        return 1;
    }

    /* The clear colour is (0.1, 0.2, 0.3, 1.0) in B8G8R8A8 order: blue 77, green 51, red 26. */
    const int want[4] = {77, 51, 26, 255};
    int bad = 0;
    for (size_t i = 0; i < W * H && !bad; i++) {
        for (int k = 0; k < 4; k++) {
            const int got = px[i * 4u + (size_t)k];
            if (got < want[k] - TOL || got > want[k] + TOL) {
                printf("FAIL: pixel %zu channel %d read %d, want %d\n", i, k, got, want[k]);
                bad = 1;
                break;
            }
        }
    }
    if (bad) {
        free(px);
        p2_gpu_destroy(gpu);
        return 1;
    }

    printf("ok: %ux%u frame rendered and read back, clear colour %d %d %d %d\n",
           W, H, px[0], px[1], px[2], px[3]);
    free(px);
    p2_gpu_destroy(gpu);
    return 0;
}
