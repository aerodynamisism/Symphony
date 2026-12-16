/* A GNM-shaped command stream reaches the Vulkan backend.
 *
 * The test builds a PM4 stream in guest memory with the guest's own packet encoding and its own
 * descriptor structures:
 *   SET_SH_REG 0x54    V# - the GCN vertex-buffer descriptor (base, stride, count, format)
 *   SET_RESOURCES      a T# - the GCN image resource descriptor for the bound texture
 *   DRAW_INDEX_AUTO    index count + VGT_DRAW_INITIATOR
 * and submits it with p2_gpu_submit(). The decoder resolves the vertex window and the texture from
 * those descriptors (guest state, not a host array) and records vkCmdDrawIndexed. The readback
 * must show the quad, the background clear colour outside it, and a colour that changes when a
 * different texture is bound - proving the bound resource is sampled rather than ignored.
 *
 * A machine without a Vulkan device skips (exit 0 with a printed reason).
 */
#include "p2gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 320u
#define H 200u
#define DMEM_SIZE 0x10000u
#define OFF_VERTICES 0x1000u
#define OFF_TEX_A 0x3000u
#define OFF_TEX_B 0x3400u

#define OP_SET_SH_REG 0x76u
#define OP_SET_RESOURCES 0xA0u
#define OP_DRAW_INDEX_AUTO 0x2Du

#define TEX_W 4u
#define TEX_H 4u

/* One vertex as the bootstrap pipeline reads it: NDC position, RGBA colour, UV. */
typedef struct {
    float position[4];
    float colour[4];
    float uv[2];
} StreamVertex;

/* One type-3 PM4 packet, in the encoding the guest's own bytes use (docs/GRAPHICS.md): type 3 in
 * bits[31:30], opcode in bits[15:8], payload dword count minus one in bits[29:16]. */
static uint32_t *emit(uint32_t *p, uint32_t opcode, const uint32_t *payload, uint32_t n)
{
    *p++ = (3u << 30) | ((n - 1u) << 16) | (opcode << 8);
    for (uint32_t i = 0; i < n; i++)
        *p++ = payload[i];
    return p;
}

/* SET_SH_REG reg, then one or more values. */
static uint32_t *emit_set_sh_reg(uint32_t *p, uint32_t reg, const uint32_t *values, uint32_t n)
{
    uint32_t payload[5];
    if (n > 4u)
        n = 4u;
    payload[0] = reg;
    for (uint32_t i = 0; i < n; i++)
        payload[i + 1u] = values[i];
    return emit(p, OP_SET_SH_REG, payload, n + 1u);
}

/* The V# the draw's vertex window comes from (GCN buffer resource descriptor, 4 dwords):
 * [39:0] base byte address, [63:50] stride, word 2 record count, word 3 [18:15] data format,
 * [31:30] type (0 = buffer). */
static uint32_t *emit_vertex_buffer(uint32_t *p, uint32_t base, uint32_t stride, uint32_t count)
{
    const uint32_t v[4] = {
        base,
        ((stride & 0x3FFFu) << 16),
        count,
        /* num_format 7, data_format 14 (32_32_32_32), type 0: the guest's own V# word holds these
         * fields at the same positions (measured V# 0x20077fac, docs/GRAPHICS.md). */
        (7u << 12) | (14u << 15),
    };
    return emit_set_sh_reg(p, 0x54u, v, 4u);
}

/* The T# the fragment sampler reads (GCN image resource descriptor, 4 dwords):
 * [37:0] base in 256-byte units, [57:52] data_format (10 = 8_8_8_8), [61:58] num_format (0 = UNORM),
 * word 2 width-1/height-1, word 3 [24:20] tiling_index (8 = DisplayLinearAligned), [31:28] type
 * (9 = Color2D). */
static uint32_t *emit_texture(uint32_t *p, uint32_t byte_base, uint32_t w, uint32_t h)
{
    const uint64_t base_field = (uint64_t)byte_base >> 8;
    const uint32_t t[4] = {
        (uint32_t)base_field,
        (uint32_t)(((base_field >> 32) & 0x3Fu) | (10u << 20)),
        (w - 1u) | ((h - 1u) << 14),
        (8u << 20) | (9u << 28),
    };
    uint32_t payload[5];
    payload[0] = 1u; /* one T# record in this packet */
    memcpy(&payload[1], t, sizeof t);
    return emit(p, OP_SET_RESOURCES, payload, 5u);
}

/* DRAW_INDEX_AUTO: index count, then the VGT_DRAW_INITIATOR word. */
static uint32_t *emit_draw_index_auto(uint32_t *p, uint32_t index_count)
{
    const uint32_t payload[2] = {index_count, 0u};
    return emit(p, OP_DRAW_INDEX_AUTO, payload, 2u);
}

static unsigned char *fill_texture(unsigned char *tex, unsigned char r, unsigned char g,
                                   unsigned char b, unsigned char a)
{
    for (unsigned i = 0; i < TEX_W * TEX_H; i++) {
        tex[i * 4 + 0] = r;
        tex[i * 4 + 1] = g;
        tex[i * 4 + 2] = b;
        tex[i * 4 + 3] = a;
    }
    return tex;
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
        printf("FAIL [%s]: %zu drawn pixels, expected about %zu\n", label, drawn, expect);
        ok = 0;
    } else {
        printf("ok [%s]: TL B%d G%d R%d, centre B%d G%d R%d, %zu drawn pixels\n", label,
               px[(55u * W + 85u) * 4u], px[(55u * W + 85u) * 4u + 1], px[(55u * W + 85u) * 4u + 2],
               px[(100u * W + 160u) * 4u], px[(100u * W + 160u) * 4u + 1],
               px[(100u * W + 160u) * 4u + 2], drawn);
    }
    return ok;
}

int main(void)
{
    p2_gpu_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.app_name = "p2gpu stream test";
    cfg.width = W;
    cfg.height = H;
    cfg.headless = 1;

    char err[256] = {0};
    p2_gpu *gpu = p2_gpu_create(&cfg, err, sizeof err);
    if (!gpu) {
        printf("SKIP: no Vulkan device here (%s)\n", err[0] ? err : "no message");
        return 0;
    }

    unsigned char *dmem = calloc(1, DMEM_SIZE);
    unsigned char *px = malloc((size_t)W * H * 4u);
    if (!dmem || !px) {
        printf("FAIL: out of memory\n");
        free(dmem);
        free(px);
        p2_gpu_destroy(gpu);
        return 1;
    }

    /* The quad as a triangle list: (TL,TR,BR) then (TL,BR,BL). DRAW_INDEX_AUTO has no index
     * buffer, so the buffer carries six records and the draw's indices are 0..5. */
    const StreamVertex verts[6] = {
        {{-0.5f, -0.5f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{ 0.5f, -0.5f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        {{ 0.5f,  0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f}},
        {{-0.5f, -0.5f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{ 0.5f,  0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f}},
        {{-0.5f,  0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 1.0f}},
    };
    memcpy(dmem + OFF_VERTICES, verts, sizeof verts);

    /* Texture A: quarter red, three-quarter green, full blue (bytes R G B A).
     * Texture B: pure green. Both are 4x4 and uniform, so sampling returns the texel exactly. */
    fill_texture(dmem + OFF_TEX_A, 64, 192, 255, 255);
    fill_texture(dmem + OFF_TEX_B, 0, 255, 0, 255);

    int ok = 1;

    /* Run A: no texture bound. The default 1x1 white texture leaves the vertex colour alone. */
    {
        uint32_t *p = (uint32_t *)(dmem + 0);
        p = emit_vertex_buffer(p, OFF_VERTICES, (uint32_t)sizeof(StreamVertex), 6u);
        p = emit_draw_index_auto(p, 6u);
        const size_t bytes = (size_t)((unsigned char *)p - dmem);
        if (p2_gpu_submit(gpu, dmem, DMEM_SIZE, 0, bytes) != 0) {
            printf("FAIL [unbound]: submit: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else if (p2_gpu_read_pixels(gpu, px, (size_t)W * H * 4u) != 0) {
            printf("FAIL [unbound]: readback: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else {
            const struct probe probes[] = {
                {85, 55, 0, 0, 255, 24, "top-left red"},
                {160, 100, 129, 0, 127, 12, "centre on red-blue diagonal"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], "unbound") && ok;
        }
        memset(dmem, 0, 0x400u); /* clear the command area for the next stream */
    }

    /* Run B/C: SET_RESOURCES binds a T# (texture A, then texture B); the fragment shader samples
     * it and the vertex colour is multiplied by the texel. */
    unsigned char tl_texa_r = 0, tl_texb_r = 0;
    for (int run = 0; run < 2; run++) {
        uint32_t *p = (uint32_t *)(dmem + 0);
        p = emit_vertex_buffer(p, OFF_VERTICES, (uint32_t)sizeof(StreamVertex), 6u);
        p = emit_texture(p, run == 0 ? OFF_TEX_A : OFF_TEX_B, TEX_W, TEX_H);
        p = emit_draw_index_auto(p, 6u);
        const size_t bytes = (size_t)((unsigned char *)p - dmem);
        const char *label = run == 0 ? "texture A" : "texture B";
        if (p2_gpu_submit(gpu, dmem, DMEM_SIZE, 0, bytes) != 0) {
            printf("FAIL [%s]: submit: %s\n", label, p2_gpu_last_error(gpu));
            ok = 0;
            continue;
        }
        if (p2_gpu_read_pixels(gpu, px, (size_t)W * H * 4u) != 0) {
            printf("FAIL [%s]: readback: %s\n", label, p2_gpu_last_error(gpu));
            ok = 0;
            continue;
        }
        if (run == 0) {
            /* TL red 246,5,14 * texel 64/192/255 / 255 -> R 62, G 4, B 14
             * centre (R 127, G 0, B 129) * (0.25, 0.75, 1.0) -> R 32, G 0, B 129 */
            const struct probe probes[] = {
                {85, 55, 14, 4, 62, 12, "top-left red x texture A"},
                {160, 100, 129, 0, 32, 12, "centre x texture A"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], label) && ok;
            tl_texa_r = px[(55u * W + 85u) * 4u + 2];
        } else {
            /* TL red 246,5,14 * pure green -> R 0, G 5, B 0 */
            const struct probe probes[] = {
                {85, 55, 0, 5, 0, 12, "top-left red x texture B"},
                {160, 100, 0, 0, 0, 12, "centre x texture B"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], label) && ok;
            tl_texb_r = px[(55u * W + 85u) * 4u + 2];
        }
        memset(dmem, 0, 0x400u);
    }

    /* The bound resources must change the drawn colour: A gives R ~62, B gives R ~0. */
    if (tl_texa_r < 40 || tl_texa_r > 80) {
        printf("FAIL: texture A top-left red read %u, expected about 62\n", tl_texa_r);
        ok = 0;
    }
    if (tl_texb_r > 15) {
        printf("FAIL: texture B top-left red read %u, expected about 0\n", tl_texb_r);
        ok = 0;
    }
    if (tl_texa_r - tl_texb_r < 30) {
        printf("FAIL: texture A (%u) and texture B (%u) did not change the colour\n",
               tl_texa_r, tl_texb_r);
        ok = 0;
    }
    if (ok)
        printf("ok: bound resources differ: texture A TL R=%u, texture B TL R=%u\n",
               tl_texa_r, tl_texb_r);

    /* A malformed DRAW_INDEX_AUTO with the guest's measured 0xC0017900 payload (the
     * SET_UCONFIG_REG header that follows it) is refused, but its two payload dwords
     * are still consumed: the valid draw after it must render.  This is the packet
     * walk's guard against a nonsensical extent and against a one-packet desync. */
    {
        uint32_t *p = (uint32_t *)(dmem + 0);
        p = emit_vertex_buffer(p, OFF_VERTICES, (uint32_t)sizeof(StreamVertex), 6u);
        p = emit_texture(p, OFF_TEX_A, TEX_W, TEX_H);
        p = emit_draw_index_auto(p, 0xC0017900u);
        p = emit_vertex_buffer(p, OFF_VERTICES, (uint32_t)sizeof(StreamVertex), 6u);
        p = emit_texture(p, OFF_TEX_A, TEX_W, TEX_H);
        p = emit_draw_index_auto(p, 6u);
        const size_t bytes = (size_t)((unsigned char *)p - dmem);
        if (p2_gpu_submit(gpu, dmem, DMEM_SIZE, 0, bytes) != 0) {
            printf("FAIL [malformed draw guard]: submit: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else if (p2_gpu_read_pixels(gpu, px, (size_t)W * H * 4u) != 0) {
            printf("FAIL [malformed draw guard]: readback: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else {
            const struct probe probes[] = {
                {85, 55, 14, 4, 62, 12, "valid draw after the refused extent"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0],
                                "malformed draw guard") && ok;
        }
    }

    /* A guest rewrite of texture bytes under the same T# descriptor must be seen by the next
     * submission, and a submission opened with p2_gpu_begin_submission()/end_submission() must
     * decode and sample normally. This is the cache-validation path the BC3 atlas relies on. */
    {
        fill_texture(dmem + OFF_TEX_A, 0, 255, 0, 255); /* pure green */
        uint32_t *p = (uint32_t *)(dmem + 0);
        p = emit_vertex_buffer(p, OFF_VERTICES, (uint32_t)sizeof(StreamVertex), 6u);
        p = emit_texture(p, OFF_TEX_A, TEX_W, TEX_H);
        p = emit_draw_index_auto(p, 6u);
        const size_t bytes = (size_t)((unsigned char *)p - dmem);
        if (p2_gpu_begin_submission(gpu) != 0) {
            printf("FAIL [texture rewrite]: begin_submission failed\n");
            ok = 0;
        } else if (p2_gpu_submit(gpu, dmem, DMEM_SIZE, 0, bytes) != 0) {
            printf("FAIL [texture rewrite]: submit: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else if (p2_gpu_end_submission(gpu) != 0) {
            printf("FAIL [texture rewrite]: end_submission failed\n");
            ok = 0;
        } else if (p2_gpu_read_pixels(gpu, px, (size_t)W * H * 4u) != 0) {
            printf("FAIL [texture rewrite]: readback: %s\n", p2_gpu_last_error(gpu));
            ok = 0;
        } else {
            const struct probe probes[] = {
                {85, 55, 0, 5, 0, 12, "top-left red x rewritten green texture"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], "texture rewrite") && ok;
        }
        memset(dmem, 0, 0x400u);
    }

    free(dmem);
    free(px);
    p2_gpu_destroy(gpu);
    printf(ok ? "PASS: gpu_stream\n" : "FAILED: gpu_stream\n");
    return ok ? 0 : 1;
}
