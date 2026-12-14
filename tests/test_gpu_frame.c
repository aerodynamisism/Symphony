/* The vendored GPU module renders a frame and hands the pixels back.
 *
 * Two things are checked on the host's own Vulkan device:
 *   1. a clear colour the render pass wrote comes back through the readback path (a frame of
 *      zeros fails, so a broken copy or a skipped render pass does not pass by accident);
 *   2. an indexed draw (vkCmdDrawIndexed) through the bootstrap shader modules puts a quad in the
 *      centre of the target with interpolated corner colours, leaves the background at the clear
 *      colour, and covers the expected pixel count. Both shader modules are also run through
 *      spirv-val when that tool is on the machine; if it is missing the test says so.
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

static const unsigned char CLEAR[4] = {76, 51, 25, 255}; /* B G R A of (0.1, 0.2, 0.3, 1.0) */

static int near(const unsigned char *p, int b, int g, int r, int a, int tol)
{
    return abs((int)p[0] - b) <= tol && abs((int)p[1] - g) <= tol &&
           abs((int)p[2] - r) <= tol && abs((int)p[3] - a) <= tol;
}

static int check_clear(const unsigned char *px)
{
    for (size_t i = 0; i < W * H; i++) {
        if (!near(px + i * 4u, CLEAR[0], CLEAR[1], CLEAR[2], CLEAR[3], TOL)) {
            printf("FAIL: clear pixel %zu read %d %d %d %d, want %d %d %d %d\n", i,
                   px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3],
                   CLEAR[0], CLEAR[1], CLEAR[2], CLEAR[3]);
            return 0;
        }
    }
    return 1;
}

static int run_spirv_val(int stage, const char *name)
{
    if (system("command -v spirv-val >/dev/null 2>&1") != 0) {
        printf("note: spirv-val is not installed; %s module not externally validated\n", name);
        return 1;
    }
    const size_t cap = 4096;
    uint32_t *words = malloc(cap * sizeof(uint32_t));
    if (!words)
        return 0;
    const size_t count = p2_gpu_shader_spirv(stage, words, cap);
    if (count == 0 || count > cap) {
        printf("FAIL: %s module has %zu words\n", name, count);
        free(words);
        return 0;
    }
    char path[128], cmd[256];
    snprintf(path, sizeof path, "/tmp/symphony_%s.spv", name);
    snprintf(cmd, sizeof cmd, "spirv-val --target-env vulkan1.0 %s", path);
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("FAIL: cannot write %s\n", path);
        free(words);
        return 0;
    }
    fwrite(words, sizeof(uint32_t), count, f);
    fclose(f);
    free(words);
    const int rc = system(cmd);
    remove(path);
    if (rc != 0) {
        printf("FAIL: spirv-val rejected the %s module (exit %d)\n", name, rc);
        return 0;
    }
    printf("ok: spirv-val accepted the %s module (%zu words)\n", name, count);
    return 1;
}

static int run_draw(p2_gpu *gpu, unsigned char *px)
{
    /* A quad from (-0.5,-0.5) to (0.5,0.5) in NDC: pixels x=[80,240), y=[50,150) on 320x200.
     * Vulkan's framebuffer origin is top-left, so y=-0.5 is the top edge. */
    static const p2_gpu_vertex verts[4] = {
        {{-0.5f, -0.5f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}}, /* top-left: red */
        {{ 0.5f, -0.5f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}}, /* top-right: green */
        {{ 0.5f,  0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}}, /* bottom-right: blue */
        {{-0.5f,  0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}}, /* bottom-left: white */
    };
    static const uint16_t indices[6] = {0, 1, 2, 0, 2, 3};

    if (p2_gpu_draw_indexed(gpu, verts, 4, indices, 6) != 0) {
        printf("FAIL: draw_indexed: %s\n", p2_gpu_last_error(gpu));
        return 0;
    }
    if (p2_gpu_read_pixels(gpu, px, (size_t)W * H * 4u) != 0) {
        printf("FAIL: readback after draw: %s\n", p2_gpu_last_error(gpu));
        return 0;
    }

    /* Probe points are 5 px inside the quad, where the bilinear colour has ~3 % of the next
     * vertex in it, so the tolerance is 24. The centre (160,100) lies on the 0-2 diagonal
     * (red to blue; the green vertex has weight 0 there) and reads (127, 0, 129) in RGB; the
     * top-middle probe (160,55) mixes red and green with a little blue. */
    int ok = 1;
    struct { unsigned x, y; int b, g, r; int tol; const char *what; } probe[] = {
        {85, 55, 0, 0, 255, 24, "top-left red"},
        {235, 55, 0, 255, 0, 24, "top-right green"},
        {235, 145, 255, 0, 0, 24, "bottom-right blue"},
        {85, 145, 255, 255, 255, 24, "bottom-left white"},
        {160, 100, 129, 0, 127, 12, "centre on the red-blue diagonal"},
        {160, 55, 14, 114, 127, 24, "top-middle red-green mix"},
        {5, 5, CLEAR[0], CLEAR[1], CLEAR[2], 3, "corner still clear"},
        {160, 5, CLEAR[0], CLEAR[1], CLEAR[2], 3, "top edge still clear"},
        {5, 100, CLEAR[0], CLEAR[1], CLEAR[2], 3, "left edge still clear"},
        {300, 180, CLEAR[0], CLEAR[1], CLEAR[2], 3, "bottom-right still clear"},
    };
    for (size_t i = 0; i < sizeof probe / sizeof probe[0]; i++) {
        const unsigned char *p = px + ((size_t)probe[i].y * W + probe[i].x) * 4u;
        if (!near(p, probe[i].b, probe[i].g, probe[i].r, 255, probe[i].tol)) {
            printf("FAIL: %s at (%u,%u) read %d %d %d %d, want %d %d %d\n", probe[i].what,
                   probe[i].x, probe[i].y, p[0], p[1], p[2], p[3], probe[i].b, probe[i].g,
                   probe[i].r);
            ok = 0;
        }
    }

    size_t drawn = 0, background = 0;
    for (size_t i = 0; i < W * H; i++) {
        if (near(px + i * 4u, CLEAR[0], CLEAR[1], CLEAR[2], CLEAR[3], 3))
            background++;
        else
            drawn++;
    }
    const size_t expect = 160u * 100u;
    if (drawn < expect - 400 || drawn > expect + 400) {
        printf("FAIL: %zu drawn pixels, expected about %zu\n", drawn, expect);
        ok = 0;
    }
    if (background < W * H - expect - 400 || background > W * H - expect + 400) {
        printf("FAIL: %zu background pixels, expected about %zu\n", background, W * H - expect);
        ok = 0;
    }
    printf("ok: quad readback: TL %d %d %d %d, TR %d %d %d %d, centre %d %d %d %d, "
           "corner %d %d %d %d, %zu drawn / %zu background pixels\n",
           px[(55u * W + 85u) * 4u], px[(55u * W + 85u) * 4u + 1], px[(55u * W + 85u) * 4u + 2],
           px[(55u * W + 85u) * 4u + 3],
           px[(55u * W + 235u) * 4u], px[(55u * W + 235u) * 4u + 1],
           px[(55u * W + 235u) * 4u + 2], px[(55u * W + 235u) * 4u + 3],
           px[(100u * W + 160u) * 4u], px[(100u * W + 160u) * 4u + 1],
           px[(100u * W + 160u) * 4u + 2], px[(100u * W + 160u) * 4u + 3],
           px[0], px[1], px[2], px[3], drawn, background);
    return ok;
}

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

    int ok = 1;
    ok = ok && run_spirv_val(0, "vs");
    ok = ok && run_spirv_val(1, "fs");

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

    /* 1. clear and read back, unchanged from the (oi) test */
    if (p2_gpu_read_pixels(gpu, px, bytes) != 0) {
        printf("FAIL: readback: %s\n", p2_gpu_last_error(gpu));
        ok = 0;
    } else if (!check_clear(px)) {
        ok = 0;
    } else {
        printf("ok: %ux%u frame rendered and read back, clear colour %d %d %d %d\n",
               W, H, px[0], px[1], px[2], px[3]);
    }

    /* 2. indexed draw with interpolated per-vertex colour over that clear */
    if (ok)
        ok = run_draw(gpu, px);

    free(px);
    p2_gpu_destroy(gpu);
    printf(ok ? "PASS: gpu_frame\n" : "FAILED: gpu_frame\n");
    return ok ? 0 : 1;
}
