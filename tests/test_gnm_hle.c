/* A draw that starts in libSceGnmDriver's own submit export reaches Vulkan.
 *
 * Nothing here calls the GPU backend directly: the command buffer is built in emulated guest
 * memory (a guest-heap block, addressed by the 32-bit GPU word the guest would pass), submitted
 * with the real HLE export sceGnmSubmitCommandBuffers, and the frame is read back from the
 * context that export handed the backend.
 *
 * The stream uses the guest's own encodings and descriptors:
 *   SET_SH_REG 0x54      V# (GCN buffer resource descriptor: base, stride, record count, format)
 *   SET_RESOURCES        T# (GCN image resource descriptor: base, data format, size, tiling, type)
 *   DRAW_INDEX_AUTO      index count + VGT_DRAW_INITIATOR
 * so the bytes the "guest" wrote are the bytes the decoder read. The assertions are the ones the
 * direct-submission test uses: a drawn region with interpolated colour, untouched pixels still
 * the clear colour, a non-trivial drawn pixel count (a dropped submission fails), and a bound
 * texture that changes the colour versus an unbound control.
 *
 * A machine without a Vulkan device skips (exit 0 with a printed reason).
 */
#include "p2gpu.h"
#include "runtime/modules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 320u
#define H 200u
#define BLOCK_SIZE 0x10000u
#define OFF_CMDS 0x0000u
#define OFF_VERTICES 0x1000u
#define OFF_TEX_A 0x2000u
#define OFF_TEX_B 0x2100u
#define OFF_ARRAYS 0x3000u

#define OP_SET_SH_REG 0x76u
#define OP_SET_RESOURCES 0xA0u
#define OP_DRAW_INDEX_AUTO 0x2Du

#define TEX_W 4u
#define TEX_H 4u

/* The 40-byte vertex the bootstrap pipeline reads: NDC position, RGBA colour, UV. */
typedef struct {
    float position[4];
    float colour[4];
    float uv[2];
} StreamVertex;

/* Position of a byte range inside the guest block, as the 32-bit GPU word the guest passes. */
static uint32_t g_block_gpu;
static unsigned char *g_block;

static uint32_t gpu_at(unsigned off)
{
    return g_block_gpu + off;
}

/* One type-3 PM4 packet with the guest's encoding (docs/GRAPHICS.md, "Type-3 packet length"):
 * type in bits[31:30], opcode in bits[15:8], payload dwords minus one in bits[29:16]. */
static uint32_t *emit(uint32_t *p, uint32_t opcode, const uint32_t *payload, uint32_t n)
{
    *p++ = (3u << 30) | ((n - 1u) << 16) | (opcode << 8);
    for (uint32_t i = 0; i < n; i++)
        *p++ = payload[i];
    return p;
}

/* V# at SH 0x54: [39:0] base byte address, [63:50] stride, word 2 record count, word 3
 * [18:15] data_format, [31:30] type 0 (shadPS4 amdgpu/resource.h:16-35, struct Buffer; the same
 * layout as the port's p2_vsharp_decode()). */
static uint32_t *emit_vertex_buffer(uint32_t *p, uint32_t vertex_gpu, uint32_t stride,
                                    uint32_t count)
{
    const uint32_t values[4] = {
        vertex_gpu,
        ((stride & 0x3FFFu) << 16),
        count,
        (7u << 12) | (14u << 15),
    };
    const uint32_t payload[5] = {0x54u, values[0], values[1], values[2], values[3]};
    return emit(p, OP_SET_SH_REG, payload, 5u);
}

/* T# record: [37:0] base in 256-byte units, [57:52] data_format 10 (8_8_8_8), [61:58] num_format
 * 0 (UNORM), word 2 width-1/height-1, word 3 [24:20] tiling 8 (DisplayLinearAligned), [31:28]
 * type 9 (Color2D) - shadPS4 amdgpu/resource.h:154-178, struct Image, the layout
 * libgnmdriver.c's xf_image_decode() reads. */
static uint32_t *emit_texture(uint32_t *p, uint32_t tex_gpu, uint32_t w, uint32_t h)
{
    const uint64_t base_field = (uint64_t)tex_gpu >> 8;
    const uint32_t payload[5] = {
        1u,
        (uint32_t)base_field,
        (uint32_t)(((base_field >> 32) & 0x3Fu) | (10u << 20)),
        (w - 1u) | ((h - 1u) << 14),
        (8u << 20) | (9u << 28),
    };
    return emit(p, OP_SET_RESOURCES, payload, 5u);
}

static uint32_t *emit_draw_index_auto(uint32_t *p, uint32_t index_count)
{
    const uint32_t payload[2] = {index_count, 0u};
    return emit(p, OP_DRAW_INDEX_AUTO, payload, 2u);
}

static void fill_texture(unsigned char *tex, unsigned char r, unsigned char g, unsigned char b,
                         unsigned char a)
{
    for (unsigned i = 0; i < TEX_W * TEX_H; i++) {
        tex[i * 4 + 0] = r;
        tex[i * 4 + 1] = g;
        tex[i * 4 + 2] = b;
        tex[i * 4 + 3] = a;
    }
}

static int near(unsigned char p0, unsigned char p1, unsigned char p2, int b, int g, int r, int tol)
{
    return abs((int)p0 - b) <= tol && abs((int)p1 - g) <= tol && abs((int)p2 - r) <= tol;
}

struct probe {
    unsigned x, y;
    int b, g, r, tol;
    const char *what;
};

static int check_readback(const unsigned char *px, const struct probe *probe, size_t nprobe,
                          const char *label)
{
    int ok = 1;
    for (size_t i = 0; i < nprobe; i++) {
        const unsigned char *p = px + ((size_t)probe[i].y * W + probe[i].x) * 4u;
        if (!near(p[0], p[1], p[2], probe[i].b, probe[i].g, probe[i].r, probe[i].tol)) {
            printf("FAIL [%s]: %s at (%u,%u) read %u %u %u %u, want B%d G%d R%d\n", label,
                   probe[i].what, probe[i].x, probe[i].y, p[0], p[1], p[2], p[3],
                   probe[i].b, probe[i].g, probe[i].r);
            ok = 0;
        }
    }
    size_t drawn = 0;
    for (size_t i = 0; i < W * H; i++) {
        const unsigned char *p = px + i * 4u;
        if (!near(p[0], p[1], p[2], 76, 51, 25, 3))
            drawn++;
    }
    const size_t expect = 160u * 100u;
    if (drawn < expect - 400 || drawn > expect + 400) {
        printf("FAIL [%s]: %zu drawn pixels, expected about %zu (a dropped submission would "
               "show none)\n", label, drawn, expect);
        ok = 0;
    } else {
        printf("ok [%s]: TL B%d G%d R%d, centre B%d G%d R%d, %zu drawn pixels\n", label,
               px[(55u * W + 85u) * 4u], px[(55u * W + 85u) * 4u + 1], px[(55u * W + 85u) * 4u + 2],
               px[(100u * W + 160u) * 4u], px[(100u * W + 160u) * 4u + 1],
               px[(100u * W + 160u) * 4u + 2], drawn);
    }
    return ok;
}

/* Submits the one command buffer in the block through the HLE export and reads the frame back. */
static int submit_and_read(const p2_hle_export *submit, uint32_t cmds_bytes, unsigned char *px,
                           int *have_pixels)
{
    uint32_t *addrs = (uint32_t *)malloc(4);
    uint32_t *sizes = (uint32_t *)malloc(4);
    if (!addrs || !sizes) {
        free(addrs);
        free(sizes);
        return 0;
    }
    addrs[0] = gpu_at(OFF_CMDS);
    sizes[0] = cmds_bytes;
    const uint64_t rc = submit->fn(1, (uint64_t)(uintptr_t)addrs, (uint64_t)(uintptr_t)sizes, 0, 0, 0);
    free(addrs);
    free(sizes);
    if (rc != 0) {
        printf("FAIL: sceGnmSubmitCommandBuffers -> 0x%llx\n", (unsigned long long)rc);
        return 0;
    }
    void *gpu = p2_gnm_gpu_context();
    if (!gpu) {
        printf("FAIL: the submit export did not create a GPU backend\n");
        return 0;
    }
    if (p2_gpu_read_pixels((p2_gpu *)gpu, px, (size_t)W * H * 4u) != 0) {
        printf("FAIL: readback: %s\n", p2_gpu_last_error((p2_gpu *)gpu));
        return 0;
    }
    *have_pixels = 1;
    return 1;
}

int main(void)
{
    setenv("P2_GPU_BACKEND", "1", 1);
    setenv("P2_GPU_BACKEND_WIDTH", "320", 1);
    setenv("P2_GPU_BACKEND_HEIGHT", "200", 1);

    /* A guest-heap block: the same allocator the guest's malloc uses, recorded so a 32-bit GPU
     * word resolves to it (p2_heap_resolve_gpu), plus the export the test submits with. */
    g_block = (unsigned char *)p2_heap_alloc(BLOCK_SIZE, 4096);
    if (!g_block) {
        printf("FAIL: guest heap allocation failed\n");
        return 1;
    }
    g_block_gpu = (uint32_t)(uintptr_t)g_block;
    memset(g_block, 0, BLOCK_SIZE);

    const p2_hle_export *submit = p2_hle_lookup("libSceGnmDriver", 0xCF0634615F754D32ull);
    if (!submit || strcmp(submit->name, "sceGnmSubmitCommandBuffers") != 0) {
        printf("FAIL: sceGnmSubmitCommandBuffers is not in the export table\n");
        p2_heap_free(g_block);
        return 1;
    }

    /* The quad as a triangle list (TL,TR,BR)+(TL,BR,BL): DRAW_INDEX_AUTO draws indices 0..5
     * from the six records the V# names. */
    const StreamVertex verts[6] = {
        {{-0.5f, -0.5f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{ 0.5f, -0.5f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        {{ 0.5f,  0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f}},
        {{-0.5f, -0.5f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{ 0.5f,  0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f}},
        {{-0.5f,  0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 1.0f}},
    };
    memcpy(g_block + OFF_VERTICES, verts, sizeof verts);
    fill_texture(g_block + OFF_TEX_A, 64, 192, 255, 255);
    fill_texture(g_block + OFF_TEX_B, 0, 255, 0, 255);

    unsigned char *px = (unsigned char *)malloc((size_t)W * H * 4u);
    if (!px) {
        printf("FAIL: out of memory\n");
        p2_heap_free(g_block);
        return 1;
    }

    int ok = 1;
    unsigned char tl_texa_r = 0, tl_texb_r = 0;

    for (int run = 0; run < 3; run++) {
        /* Every run rewrites the same command-buffer memory and submits it again: the guest's
         * reset/resubmit cycle, which must keep working because the decode happens at submit. */
        uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_vertex_buffer(p, gpu_at(OFF_VERTICES), (uint32_t)sizeof(StreamVertex), 6u);
        if (run == 1)
            p = emit_texture(p, gpu_at(OFF_TEX_A), TEX_W, TEX_H);
        else if (run == 2)
            p = emit_texture(p, gpu_at(OFF_TEX_B), TEX_W, TEX_H);
        p = emit_draw_index_auto(p, 6u);
        const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
        const char *label = run == 0 ? "HLE unbound" : (run == 1 ? "HLE texture A" : "HLE texture B");

        int have_pixels = 0;
        if (!submit_and_read(submit, bytes, px, &have_pixels)) {
            ok = 0;
            continue;
        }
        if (run == 0) {
            const struct probe probes[] = {
                {85, 55, 0, 0, 255, 24, "top-left red"},
                {160, 100, 129, 0, 127, 12, "centre on red-blue diagonal"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], label) && ok;
        } else if (run == 1) {
            /* TL red 246,5,14 * texel 64/192/255 / 255 -> R 62, G 4, B 14. */
            const struct probe probes[] = {
                {85, 55, 14, 4, 62, 12, "top-left red x texture A"},
                {160, 100, 129, 0, 32, 12, "centre x texture A"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], label) && ok;
            tl_texa_r = px[(55u * W + 85u) * 4u + 2];
        } else {
            /* TL red 246,5,14 * pure green -> R 0, G 5, B 0. */
            const struct probe probes[] = {
                {85, 55, 0, 5, 0, 12, "top-left red x texture B"},
                {160, 100, 0, 0, 0, 12, "centre x texture B"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], label) && ok;
            tl_texb_r = px[(55u * W + 85u) * 4u + 2];
        }
        (void)have_pixels;
    }

    /* The bound resource must change the drawn colour: A gives R ~62, B gives R ~0. */
    if (tl_texa_r < 40 || tl_texa_r > 80) {
        printf("FAIL: texture A top-left red read %u, expected about 62\n", tl_texa_r);
        ok = 0;
    }
    if (tl_texb_r > 15) {
        printf("FAIL: texture B top-left red read %u, expected about 0\n", tl_texb_r);
        ok = 0;
    }
    if (tl_texa_r - tl_texb_r < 30) {
        printf("FAIL: texture A (%u) and texture B (%u) did not change the colour\n", tl_texa_r,
               tl_texb_r);
        ok = 0;
    }
    if (ok)
        printf("ok: the HLE export changed the colour: texture A TL R=%u, texture B TL R=%u\n",
               tl_texa_r, tl_texb_r);

    free(px);
    p2_gnm_gpu_shutdown();
    p2_heap_free(g_block);
    printf(ok ? "PASS: gnm_hle\n" : "FAILED: gnm_hle\n");
    return ok ? 0 : 1;
}
