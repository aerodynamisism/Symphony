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
#include <unistd.h>

#define W 320u
#define H 200u
#define BLOCK_SIZE 0x10000u
#define OFF_CMDS 0x0000u
#define OFF_VERTICES 0x1000u
#define OFF_TEX_A 0x2000u
#define OFF_TEX_B 0x2100u
#define OFF_TEX_C 0x2200u
#define OFF_ARRAYS 0x3000u
#define OFF_VS 0x4000u
#define OFF_PS 0x4200u
#define OFF_POS 0x4400u
#define OFF_COL 0x4500u
#define OFF_UV 0x4600u
#define OFF_ATTR 0x4700u
#define OFF_VSBODY 0x4800u
#define OFF_CONST 0x4900u
#define OFF_VS_REAL 0x4A00u
#define OFF_PS_REAL 0x4C00u
#define OFF_PS_SGPR 0x4D00u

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

/* The 8-dword T# at SH 0x10, as the IMAGE_SAMPLE srsrc field names it.  Identity
 * dst_sel (R,G,B,A) keeps the existing colour probes; the real B,G,R,A swizzle is
 * covered by test_guest_texture. */
static uint32_t *emit_texture_sh(uint32_t *p, uint32_t tex_gpu, uint32_t w, uint32_t h)
{
    const uint64_t base_field = (uint64_t)tex_gpu >> 8;
    uint32_t payload[9];
    payload[0] = 0x10u;
    payload[1] = (uint32_t)base_field;
    payload[2] = (uint32_t)(((base_field >> 32) & 0x3Fu) | (10u << 20));
    payload[3] = (w - 1u) | ((h - 1u) << 14);
    payload[4] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (8u << 20) | (9u << 28);
    payload[5] = (w - 1u) << 13; /* pitch-1 */
    payload[6] = 0u;
    payload[7] = 0u;
    payload[8] = 0u;
    return emit(p, OP_SET_SH_REG, payload, 9u);
}

/* The 4-dword S# at SH 0x18: wrap/wrap/wrap, bilinear, no mips. */
static uint32_t *emit_sampler_sh(uint32_t *p)
{
    const uint32_t payload[5] = {0x18u, 0u, 0u, 0x01500000u, 0u};
    return emit(p, OP_SET_SH_REG, payload, 5u);
}

/* SET_CONTEXT_REG: reg then n values.  CB_COLOR0_BASE is 0x318 (256-byte units),
 * CB_BLEND0_CONTROL 0x1E0 (bit 30 enables source-over blend), and PA_CL_VPORT_XSCALE..
 * YOFFSET 0x10F..0x112 are the guest viewport floats. */
static uint32_t *emit_context_reg(uint32_t *p, uint32_t reg, const uint32_t *values, uint32_t n)
{
    uint32_t payload[6];
    if (n > 5u)
        n = 5u;
    payload[0] = reg;
    for (uint32_t i = 0; i < n; i++)
        payload[i + 1u] = values[i];
    return emit(p, 0x69u, payload, n + 1u);
}

static uint32_t *emit_target_base(uint32_t *p, uint32_t target_gpu)
{
    const uint32_t v = target_gpu >> 8;
    return emit_context_reg(p, 0x318u, &v, 1u);
}

static uint32_t *emit_blend_control(uint32_t *p, uint32_t word)
{
    return emit_context_reg(p, 0x1E0u, &word, 1u);
}

static uint32_t *emit_viewport(uint32_t *p, float xs, float xo, float ys, float yo)
{
    uint32_t v[4];
    memcpy(&v[0], &xs, 4u);
    memcpy(&v[1], &xo, 4u);
    memcpy(&v[2], &ys, 4u);
    memcpy(&v[3], &yo, 4u);
    return emit_context_reg(p, 0x10Fu, v, 4u);
}

/* VGT_PRIMITIVE_TYPE lives in the uconfig file at 0x242; 4 is a triangle list and 6 a
 * triangle strip.  The six-index test draws are lists. */
static uint32_t *emit_primitive_type(uint32_t *p, uint32_t type)
{
    const uint32_t payload[2] = {0x242u, type};
    return emit(p, 0x79u, payload, 2u);
}

static uint32_t *emit_draw_index_auto(uint32_t *p, uint32_t index_count)
{
    const uint32_t payload[2] = {index_count, 0u};
    return emit(p, OP_DRAW_INDEX_AUTO, payload, 2u);
}

/* V# at SH 0x54 + 4*slot with an explicit data/num format (shadPS4
 * amdgpu/resource.h:16-35, struct Buffer). */
static uint32_t *emit_vertex_buffer_at(uint32_t *p, uint32_t slot, uint32_t vertex_gpu,
                                       uint32_t stride, uint32_t count, uint32_t dfmt,
                                       uint32_t nfmt)
{
    const uint32_t values[4] = {
        vertex_gpu,
        ((stride & 0x3FFFu) << 16),
        count,
        (nfmt << 12) | (dfmt << 15), /* shadPS4 amdgpu/resource.h:28-29 num_format[14:12], data_format[18:15] */
    };
    const uint32_t payload[5] = {0x54u + slot * 4u, values[0], values[1], values[2], values[3]};
    return emit(p, OP_SET_SH_REG, payload, 5u);
}

/* Binds a GCN program at SH reg lo (0x48 VS, 0x08 PS): SH_LO = addr >> 8, SH_HI = addr >> 40. */
static uint32_t *emit_program_bind(uint32_t *p, uint32_t sh_lo_reg, uint32_t prog_gpu)
{
    const uint32_t payload[3] = {sh_lo_reg, (prog_gpu >> 8) & 0xFFFFFFFFu,
                                 (uint32_t)(((uint64_t)prog_gpu >> 40) & 0xFFu)};
    return emit(p, OP_SET_SH_REG, payload, 3u);
}

/* GCN instruction encoders using the field layouts of shadPS4 frontend/decode.cpp:521-694
 * and the opcode numbers of frontend/opcodes.h.  These are the guest-shaped bytes the
 * translator must accept. */
static uint32_t *sop1_mov_literal(uint32_t *p, uint32_t sdst, uint32_t literal)
{
    *p++ = (0x17Du << 23) | (3u << 8) | (sdst << 16) | 0xFFu; /* s_mov_b32 sN, literal */
    *p++ = literal;
    return p;
}
static uint32_t vop1_mov(uint32_t vdst, uint32_t src_code)
{
    return (0x3Fu << 25) | (1u << 9) | (vdst << 17) | src_code;
}
static uint32_t vop2_mul(uint32_t vdst, uint32_t src0_code, uint32_t vsrc1)
{
    return (8u << 25) | (vdst << 17) | (vsrc1 << 9) | src0_code; /* v_mul_f32 */
}
static uint32_t *exp_export(uint32_t *p, uint32_t target, uint32_t en, uint32_t s0, uint32_t s1,
                            uint32_t s2, uint32_t s3)
{
    *p++ = (0x3Eu << 26) | (en & 0xFu) | (target << 4);
    *p++ = (s0 & 0xFFu) | ((s1 & 0xFFu) << 8) | ((s2 & 0xFFu) << 16) | ((s3 & 0xFFu) << 24);
    return p;
}
static uint32_t vintrp(uint32_t op, uint32_t vdst, uint32_t vsrc, uint32_t attr, uint32_t chan)
{
    return (0x32u << 26) | (op << 16) | (vdst << 18) | (chan << 8) | (attr << 10) | vsrc;
}
static uint32_t *mimg_sample(uint32_t *p, uint32_t dmask, uint32_t unrm, uint32_t vaddr,
                             uint32_t vdata)
{
    *p++ = (0x3Cu << 26) | (32u << 18) | ((dmask & 0xFu) << 8) | ((unrm & 1u) << 12);
    /* srsrc 1 -> T# at SH 0x10 (s4..s11), ssamp 3 -> S# at SH 0x18 (s12..s15):
     * the real fcfffe00 program's fields, and the windows these tests program. */
    *p++ = (vaddr & 0xFFu) | ((vdata & 0xFFu) << 8) | (1u << 16) | (3u << 21);
    return p;
}
static uint32_t *sopp_endpgm(uint32_t *p)
{
    *p++ = 0xBF810000u; /* SOPP, s_endpgm */
    return p;
}

/* Packs a GCN binary: 0xBEEB03FF header, version word, then the program body starting
 * at dword 2 (docs/MODULES.md, "GCN shader binary"). */
static void build_translated_programs(uint32_t *vs_dwords, uint32_t *ps_dwords)
{
    uint32_t *p = (uint32_t *)(g_block + OFF_VS);
    uint32_t *body = p + 2;
    uint32_t *q = body;
    q = sop1_mov_literal(q, 0u, 0x3FC00000u); /* s0 = 1.5f */
    *q++ = vop2_mul(8, 0, 0);                 /* v8 = s0 * v0 (pos.x) */
    *q++ = vop2_mul(9, 0, 1);                 /* v9 = s0 * v1 (pos.y) */
    *q++ = vop1_mov(10, 128);                 /* v10 = 0.0 */
    *q++ = vop1_mov(11, 242);                 /* v11 = 1.0 */
    q = exp_export(q, 12, 0xF, 8, 9, 10, 11); /* exp pos0 */
    *q++ = vop1_mov(12, 256 + 2);             /* colour -> param0 v12..v15 */
    *q++ = vop1_mov(13, 256 + 3);
    *q++ = vop1_mov(14, 256 + 4);
    *q++ = vop1_mov(15, 256 + 5);
    q = exp_export(q, 32, 0xF, 12, 13, 14, 15);
    *q++ = vop1_mov(16, 256 + 6);             /* uv -> param1 v16..v19 */
    *q++ = vop1_mov(17, 256 + 7);
    *q++ = vop1_mov(18, 128);
    *q++ = vop1_mov(19, 128);
    q = exp_export(q, 33, 0x3, 16, 17, 18, 19);
    q = sopp_endpgm(q);
    p[0] = 0xBEEB03FFu;
    p[1] = 0x00000020u;
    *vs_dwords = (uint32_t)(q - p);

    p = (uint32_t *)(g_block + OFF_PS);
    q = p + 2;
    for (uint32_t c = 0; c < 4u; c++) {
        *q++ = vintrp(0, 1 + c, 0, 0, c); /* v_interp_p1_f32 colour chan c */
        *q++ = vintrp(1, 1 + c, 0, 0, c); /* v_interp_p2_f32 */
    }
    for (uint32_t c = 0; c < 2u; c++) {
        *q++ = vintrp(0, 8 + c, 0, 1, c); /* uv = param1.x/.y */
        *q++ = vintrp(1, 8 + c, 0, 1, c);
    }
    q = mimg_sample(q, 0xF, 1, 8, 10);        /* image_sample v10..v13, v8/v9 */
    *q++ = vop2_mul(10, 256 + 10, 1);         /* v10 *= v1 */
    *q++ = vop2_mul(11, 256 + 11, 2);
    *q++ = vop2_mul(12, 256 + 12, 3);
    *q++ = vop2_mul(13, 256 + 13, 4);
    q = exp_export(q, 0, 0xF, 10, 11, 12, 13); /* exp mrt0 */
    q = sopp_endpgm(q);
    p[0] = 0xBEEB03FFu;
    p[1] = 0x00000020u;
    *ps_dwords = (uint32_t)(q - p);
}

static int validate_with_spirv_val(int stage, const char *label)
{
    const char *tool = access("/usr/sbin/spirv-val", X_OK) == 0 ? "/usr/sbin/spirv-val" : NULL;
    if (!tool) {
        printf("note: spirv-val is not installed; %s module not validated with the tool\n", label);
        return 1;
    }
    uint32_t words[4096];
    const size_t n = p2_gpu_last_translated_spirv(stage, words, sizeof words / sizeof words[0]);
    if (n == 0) {
        printf("FAIL: no translated %s module is available to validate\n", label);
        return 0;
    }
    char path[128];
    snprintf(path, sizeof path, "/tmp/symphony_%s_%d.spv", label, (int)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("FAIL: cannot write %s\n", path);
        return 0;
    }
    fwrite(words, 4, n, f);
    fclose(f);
    char cmd[256];
    snprintf(cmd, sizeof cmd, "%s %s >/dev/null 2>&1", tool, path);
    const int rc = system(cmd);
    remove(path);
    if (rc != 0) {
        printf("FAIL: spirv-val rejected the translated %s module (%zu words)\n", label, n);
        return 0;
    }
    printf("ok: spirv-val accepted the translated %s module (%zu words)\n", label, n);
    return 1;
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
                          size_t expect, const char *label)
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
    if (drawn < expect - 400 || drawn > expect + 400) {
        printf("FAIL [%s]: %zu drawn pixels, expected about %zu (a dropped submission would "
               "show none)\n", label, drawn, expect);
        ok = 0;
    } else {
        const size_t at0 = ((size_t)probe[0].y * W + probe[0].x) * 4u;
        const size_t at1 = ((size_t)probe[1].y * W + probe[1].x) * 4u;
        printf("ok [%s]: TL B%d G%d R%d, centre B%d G%d R%d, %zu drawn pixels\n", label,
               px[at0], px[at0 + 1], px[at0 + 2], px[at1], px[at1 + 1], px[at1 + 2], drawn);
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
        p = emit_primitive_type(p, 4u);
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
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 16000u, label) && ok;
        } else if (run == 1) {
            /* TL red 246,5,14 * texel 64/192/255 / 255 -> R 62, G 4, B 14. */
            const struct probe probes[] = {
                {85, 55, 14, 4, 62, 12, "top-left red x texture A"},
                {160, 100, 129, 0, 32, 12, "centre x texture A"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 16000u, label) && ok;
            tl_texa_r = px[(55u * W + 85u) * 4u + 2];
        } else {
            /* TL red 246,5,14 * pure green -> R 0, G 5, B 0. */
            const struct probe probes[] = {
                {85, 55, 0, 5, 0, 12, "top-left red x texture B"},
                {160, 100, 0, 0, 0, 12, "centre x texture B"},
                {5, 5, 76, 51, 25, 3, "corner clear"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 16000u, label) && ok;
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

    /* ---- Guest-program draw through the same HLE export -----------------------------
     * The command buffer binds guest-shaped GCN VS/PS binaries in guest heap memory via SH
     * 0x48/0x49 and 0x08/0x09, plus three V# descriptors at SH 0x54/0x58/0x5C (pos vec2,
     * colour vec4, uv vec2).  The backend must fetch the bytes from guest memory, translate
     * them to SPIR-V, and draw with that pipeline. */
    {
        const float positions[6][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f},
                                       {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
        const float colours[6][4] = {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
        const float uvs[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
        memcpy(g_block + OFF_POS, positions, sizeof positions);
        memcpy(g_block + OFF_COL, colours, sizeof colours);
        memcpy(g_block + OFF_UV, uvs, sizeof uvs);
        fill_texture(g_block + OFF_TEX_C, 255, 255, 255, 255);
        uint32_t vs_dwords = 0, ps_dwords = 0;
        build_translated_programs(&vs_dwords, &ps_dwords);
        printf("ok: guest-shaped GCN binaries: VS %u dwords, PS %u dwords (header 0xBEEB03FF)\n",
               vs_dwords, ps_dwords);

        const uint32_t tex_offs[3] = {OFF_TEX_C, OFF_TEX_A, OFF_TEX_B};
        const char *labels[3] = {"translated+white", "translated+texture A", "translated+texture B"};
        unsigned char tl_r[3] = {0, 0, 0};
        for (int run = 0; run < 3; run++) {
            uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
            p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS));
            p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS));
            p = emit_vertex_buffer_at(p, 0, gpu_at(OFF_POS), 8u, 6u, 11u, 7u);  /* 32_32 float */
            p = emit_vertex_buffer_at(p, 1, gpu_at(OFF_COL), 16u, 6u, 14u, 7u); /* 32_32_32_32 float */
            p = emit_vertex_buffer_at(p, 2, gpu_at(OFF_UV), 8u, 6u, 11u, 7u);
            p = emit_texture_sh(p, gpu_at(tex_offs[run]), TEX_W, TEX_H);
            p = emit_sampler_sh(p);
            p = emit_primitive_type(p, 4u);
        p = emit_draw_index_auto(p, 6u);
            const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
            int have_pixels = 0;
            if (!submit_and_read(submit, bytes, px, &have_pixels)) {
                ok = 0;
                continue;
            }
            if (run == 0) {
                if (p2_gpu_translated_shader_count() < 2) {
                    printf("FAIL: the submit export did not translate the guest shaders (count %llu)\n",
                           (unsigned long long)p2_gpu_translated_shader_count());
                    ok = 0;
                } else {
                    printf("ok: %llu shader program(s) translated, %llu unsupported opcode(s)\n",
                           (unsigned long long)p2_gpu_translated_shader_count(),
                           (unsigned long long)p2_gpu_unsupported_opcode_count());
                }
                if (p2_gpu_unsupported_opcode_count() != 0) {
                    printf("FAIL: %llu unsupported opcode(s) on the guest-shaped shaders\n",
                           (unsigned long long)p2_gpu_unsupported_opcode_count());
                    ok = 0;
                }
                ok = validate_with_spirv_val(0, "vs") && ok;
                ok = validate_with_spirv_val(1, "ps") && ok;
                /* White texture: the vertex colour alone.  TL is ~red, centre is on the
                 * red/blue diagonal (B ~128, R ~127), the corner is the clear colour. */
                const struct probe probes[] = {
                    {42, 27, 3, 0, 252, 12, "TL of translated quad (white texture)"},
                    {160, 100, 128, 0, 127, 12, "centre interpolated (white texture)"},
                    {5, 5, 76, 51, 25, 3, "corner clear"},
                };
                ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 36000u,
                                    labels[run]) && ok;
            } else if (run == 1) {
                /* Texture A (64,192,255): TL red * 64/255 -> R ~63, centre R ~32. */
                const struct probe probes[] = {
                    {42, 27, 3, 0, 63, 12, "TL red x texture A (sampled by translated PS)"},
                    {160, 100, 128, 0, 32, 12, "centre red/blue x texture A"},
                    {5, 5, 76, 51, 25, 3, "corner clear"},
                };
                ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 36000u,
                                    labels[run]) && ok;
            } else {
                /* Texture B (0,255,0): the red and blue channels become zero. */
                const struct probe probes[] = {
                    {42, 27, 0, 0, 0, 8, "TL red x texture B"},
                    {160, 100, 0, 0, 0, 8, "centre red/blue x texture B"},
                    {5, 5, 76, 51, 25, 3, "corner clear"},
                };
                ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 36000u,
                                    labels[run]) && ok;
            }
            tl_r[run] = px[(27u * W + 42u) * 4u + 2];
            (void)have_pixels;
        }
        if (tl_r[0] < 235 || tl_r[1] < 45 || tl_r[1] > 80 || tl_r[2] > 12) {
            printf("FAIL: translated draw resource colour TL R: white=%u A=%u B=%u\n",
                   tl_r[0], tl_r[1], tl_r[2]);
            ok = 0;
        } else {
            printf("ok: translated draw colour TL R: white=%u, texture A=%u, texture B=%u\n",
                   tl_r[0], tl_r[1], tl_r[2]);
        }
    }

    /* ---- Real-profile guest shaders: VS trampoline + fetch body, compressed PS export ----
     * The bytes below are the shapes Peggle 2 itself binds (measured in the guest run): the VS
     * starts with S_SWAPPC_B64 s[0:1] to the fetch body at SH 0x4c/0x4d, the body loads three V#
     * descriptors from the attribute table at SH 0x4e/0x4f with S_LOAD_DWORDX4 and fetches
     * attributes with MUBUF op 3/1, the tail loads the transform constants with
     * S_BUFFER_LOAD_DWORDX4 through the V# at SH 0x54 and exports POS0/PARAM0/PARAM1; the PS
     * is the guest's 16-dword fcfffd00 program (V_INTERP, V_CVT_PKRTZ_F16_F32, compressed EXP). */
    {
        const float positions[6][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f},
                                       {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
        const float colours[6][4] = {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
        const float uvs[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
        memcpy(g_block + OFF_POS, positions, sizeof positions);
        memcpy(g_block + OFF_COL, colours, sizeof colours);
        memcpy(g_block + OFF_UV, uvs, sizeof uvs);
        const float ident[16] = {1.5f, 0, 0, 0, 0, 1.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(g_block + OFF_CONST, ident, sizeof ident);
        /* Attribute table: V#0 position (32_32 float at OFF_POS), V#1 UV (32_32 float at
         * OFF_UV), V#2 colour (32_32_32_32 float at OFF_COL) - the guest's table order. */
        const uint32_t attr_vsharp[12] = {
            gpu_at(OFF_POS), 8u << 16, 6u, 0x20000000u | 0xfacu | (7u << 12) | (11u << 15),
            gpu_at(OFF_UV), 8u << 16, 6u, 0x20000000u | 0xfacu | (7u << 12) | (11u << 15),
            gpu_at(OFF_COL), 16u << 16, 6u, 0x20000000u | 0xfacu | (7u << 12) | (14u << 15),
        };
        memcpy(g_block + OFF_ATTR, attr_vsharp, sizeof attr_vsharp);
        const uint32_t body[12] = {0xc0860300u, 0xc0880304u, 0xc08a0308u, 0xbf8c007fu,
                                   0xe00c2000u, 0x80030400u, 0xe0042000u, 0x80040800u,
                                   0xe00c2000u, 0x80050c00u, 0xbf8c0000u, 0xbe802000u};
        memcpy(g_block + OFF_VSBODY, body, sizeof body);
        uint32_t *vs = (uint32_t *)(g_block + OFF_VS_REAL);
        uint32_t *q = vs;
        *q++ = 0xBEEB03FFu;
        *q++ = 0x11u;
        *q++ = 0xbe802100u; /* S_SWAPPC_B64 s[0:1], s[0:1] */
        *q++ = 0xc2800900u; /* S_BUFFER_LOAD_DWORDX4 s0,  sbase s4, offset 0 */
        *q++ = 0xc2820904u; /* s4,  offset 4 */
        *q++ = 0xc2860908u; /* s12, offset 8 */
        *q++ = 0xc284090cu; /* s8,  offset 12 */
        *q++ = 0xbf8c007fu; /* s_waitcnt */
        *q++ = 0x10000800u; *q++ = 0x10020801u; *q++ = 0x10040802u; *q++ = 0x10060803u;
        *q++ = 0x3e000a04u; *q++ = 0x3e020a05u; *q++ = 0x3e040a06u; *q++ = 0x3e060a07u;
        *q++ = 0x3e000c0cu; *q++ = 0x3e020c0du; *q++ = 0x3e040c0eu; *q++ = 0x3e060c0fu;
        *q++ = 0x3e000e08u; *q++ = 0x3e020e09u; *q++ = 0x3e040e0au; *q++ = 0x3e060e0bu;
        *q++ = 0x7e080280u; *q++ = 0x7e0a02f2u;
        *q++ = 0xf80008cfu; *q++ = 0x03020100u; /* EXP POS0  (target 12) v0..v3 */
        *q++ = 0xf800020fu; *q++ = 0x0f0e0d0cu; /* EXP PARAM0 (target 32) v12..v15 */
        *q++ = 0xf800021fu; *q++ = 0x05040908u; /* EXP PARAM1 (target 33) v4..v7? real: v8..v11 */
        *q++ = 0xbf810000u;
        const uint32_t ps_real[16] = {0xBEEB03FFu, 0x7u, 0xbefc0302u, 0xc8080000u, 0xc8090001u,
                                      0xc80c0100u, 0xc80d0101u, 0xc8100200u, 0xc8110201u,
                                      0xc8000300u, 0xc8010301u, 0x5e020702u, 0x5e000104u,
                                      0xf8001c0fu, 0x00000001u, 0xbf810000u};
        memcpy(g_block + OFF_PS_REAL, ps_real, sizeof ps_real);
        uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS_REAL));
        p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS_REAL));
        const uint32_t shptr[5] = {0x4cu, gpu_at(OFF_VSBODY), 0u, gpu_at(OFF_ATTR), 0u};
        p = emit(p, OP_SET_SH_REG, shptr, 5u);
        const uint32_t constv[5] = {0x54u, gpu_at(OFF_CONST), 16u << 16, 4u, 0x20077facu};
        p = emit(p, OP_SET_SH_REG, constv, 5u);
        p = emit_primitive_type(p, 4u);
        p = emit_draw_index_auto(p, 6u);
        const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
        int have_pixels = 0;
        if (!submit_and_read(submit, bytes, px, &have_pixels)) {
            ok = 0;
        } else {
            ok = validate_with_spirv_val(0, "real-vs") && ok;
            ok = validate_with_spirv_val(1, "real-ps") && ok;
            const struct probe probes[] = {
                {42, 27, 3, 0, 252, 12, "TL red of real-profile translated quad"},
                {160, 100, 128, 0, 127, 12, "centre interpolated (real-profile)"},
                {5, 5, 76, 51, 25, 3, "corner clear (real-profile)"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 36000u,
                                "real-profile") && ok;
        }

        /* Same VS/PS addresses and layout, different user constants: the module must come
         * from the cache and the quad must shrink to the 0.5 scale (80x50 = 4,000 px).
         * The transform reads dword 0 (x scale) and dword 5 (y scale), so an offset error
         * would move or resize the quad instead of just recolouring it. */
        const uint64_t translated_first = p2_gpu_translated_shader_count();
        const uint64_t hits_first = p2_gpu_translated_shader_cache_hits();
        const float half[16] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(g_block + OFF_CONST, half, sizeof half);
        p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS_REAL));
        p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS_REAL));
        p = emit(p, OP_SET_SH_REG, shptr, 5u);
        p = emit(p, OP_SET_SH_REG, constv, 5u);
        p = emit_primitive_type(p, 4u);
        p = emit_draw_index_auto(p, 6u);
        if (!submit_and_read(submit, (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS)),
                             px, &have_pixels)) {
            ok = 0;
        } else {
            if (p2_gpu_translated_shader_count() != translated_first) {
                printf("FAIL: constant change translated a new module (%llu -> %llu)\n",
                       (unsigned long long)translated_first,
                       (unsigned long long)p2_gpu_translated_shader_count());
                ok = 0;
            } else if (p2_gpu_translated_shader_cache_hits() <= hits_first) {
                printf("FAIL: the second draw did not reuse the cached modules\n");
                ok = 0;
            } else {
                printf("ok: constants 0x0/0x5 changed the geometry with %llu module(s), "
                       "%llu cache hit(s)\n",
                       (unsigned long long)p2_gpu_translated_shader_count(),
                       (unsigned long long)p2_gpu_translated_shader_cache_hits());
            }
            const struct probe half_probes[] = {
                {125, 80, 20, 8, 245, 40, "red-dominant top-left of the half-scale quad"},
                {160, 100, 128, 0, 127, 12, "centre on the red-blue diagonal (half scale)"},
                {42, 27, 76, 51, 25, 3, "old 1.5x TL is now clear"},
                {5, 5, 76, 51, 25, 3, "corner clear (half scale)"},
            };
            ok = check_readback(px, half_probes, sizeof half_probes / sizeof half_probes[0],
                                4000u, "real-profile half constants") && ok;
        }
    }

    /* ---- A four-index triangle strip is a quad, not one triangle ---------------------
     * The real present copy is a four-index strip.  A triangle-list pipeline draws only
     * its first triangle (half the target); the guest's own VGT_PRIMITIVE_TYPE 6 must
     * select a strip so the same four indices cover all 320x200 pixels. */
    {
        const float ident[16] = {1.5f, 0, 0, 0, 0, 1.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(g_block + OFF_CONST, ident, sizeof ident);
        const uint32_t shptr[5] = {0x4cu, gpu_at(OFF_VSBODY), 0u, gpu_at(OFF_ATTR), 0u};
        const uint32_t constv[5] = {0x54u, gpu_at(OFF_CONST), 16u << 16, 4u, 0x20077facu};
        /* A strip needs TL, TR, BR, BL in index order; the shared list has TL as its fourth
         * record.  Replace it for this draw and restore it afterwards. */
        const float strip_pos[2][2] = {{-0.5f, 0.5f}, {0.5f, 0.5f}}; /* index 2 = BL, 3 = BR */
        const float strip_col[2][4] = {{1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}};
        const float strip_uv[2][2] = {{0.0f, 1.0f}, {1.0f, 1.0f}};
        memcpy(g_block + OFF_POS + 2u * 8u, strip_pos, sizeof strip_pos);
        memcpy(g_block + OFF_COL + 2u * 16u, strip_col, sizeof strip_col);
        memcpy(g_block + OFF_UV + 2u * 8u, strip_uv, sizeof strip_uv);
        uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS_REAL));
        p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS_REAL));
        p = emit(p, OP_SET_SH_REG, shptr, 5u);
        p = emit(p, OP_SET_SH_REG, constv, 5u);
        p = emit_primitive_type(p, 6u);
        p = emit_draw_index_auto(p, 4u);
        int have_pixels = 0;
        if (!submit_and_read(submit, (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS)),
                             px, &have_pixels)) {
            ok = 0;
        } else {
            const struct probe strip_probes[] = {
                {42, 27, 3, 0, 252, 12, "TL red of the four-index strip"},
                {5, 5, 76, 51, 25, 3, "corner clear (four-index strip)"},
            };
            ok = check_readback(px, strip_probes, sizeof strip_probes / sizeof strip_probes[0],
                                36000u, "four-index strip") && ok;
        }
        /* A second strip at 2.0 scale covers the whole 320x200 target (64,000 pixels).
         * With a triangle-list pipeline this draw leaves half the target clear. */
        const float full[16] = {2.0f, 0, 0, 0, 0, 2.0f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(g_block + OFF_CONST, full, sizeof full);
        memcpy(g_block + OFF_POS + 2u * 8u, strip_pos, sizeof strip_pos);
        memcpy(g_block + OFF_COL + 2u * 16u, strip_col, sizeof strip_col);
        memcpy(g_block + OFF_UV + 2u * 8u, strip_uv, sizeof strip_uv);
        p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS_REAL));
        p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS_REAL));
        p = emit(p, OP_SET_SH_REG, shptr, 5u);
        p = emit(p, OP_SET_SH_REG, constv, 5u);
        p = emit_primitive_type(p, 6u);
        p = emit_draw_index_auto(p, 4u);
        if (!submit_and_read(submit, (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS)),
                             px, &have_pixels)) {
            ok = 0;
        } else {
            const struct probe full_probes[] = {
                {42, 27, 35, 69, 221, 20, "TL sampled colour of the full-target strip"},
                {160, 100, 128, 254, 127, 12, "centre of the full-target strip"},
            };
            ok = check_readback(px, full_probes, sizeof full_probes / sizeof full_probes[0],
                                64000u, "full-target strip") && ok;
        }

        const float br_pos[2] = {0.5f, 0.5f};
        const float br_col[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        const float br_uv[2] = {1.0f, 1.0f};
        const float tl_pos[2] = {-0.5f, -0.5f};
        const float tl_col[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        const float tl_uv[2] = {0.0f, 0.0f};
        memcpy(g_block + OFF_POS + 2u * 8u, br_pos, sizeof br_pos);
        memcpy(g_block + OFF_COL + 2u * 16u, br_col, sizeof br_col);
        memcpy(g_block + OFF_UV + 2u * 8u, br_uv, sizeof br_uv);
        memcpy(g_block + OFF_POS + 3u * 8u, tl_pos, sizeof tl_pos);
        memcpy(g_block + OFF_COL + 3u * 16u, tl_col, sizeof tl_col);
        memcpy(g_block + OFF_UV + 3u * 8u, tl_uv, sizeof tl_uv);
    }

    /* ---- Pixel user data through the cached module ----------------------------------
     * A pixel program that reads SGPR s0 (SH 0x0c) and exports it as a constant red
     * colour.  Two draws use the same VS/PS addresses and layout and differ only in
     * the SH 0x0c value: the module must come from the cache and the red channel must
     * change from 1.0 (255) to 0.25 (64). */
    {
        uint32_t *ps = (uint32_t *)(g_block + OFF_PS_SGPR);
        uint32_t *q = ps + 2;
        *q++ = vop1_mov(0, 0);                    /* v0 = s0 (pixel user data) */
        q = exp_export(q, 0, 0xF, 0, 1, 2, 3);    /* exp mrt0 = (s0, 0, 0, 0) */
        q = sopp_endpgm(q);
        ps[0] = 0xBEEB03FFu;
        ps[1] = 0x00000020u;
        const uint32_t values[2] = {0x3F800000u, 0x3E800000u}; /* 1.0, 0.25 */
        const unsigned wanted[2] = {255u, 64u};
        uint64_t translated_first = 0, hits_first = 0;
        for (int run = 0; run < 2; run++) {
            uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
            p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS));
            p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS_SGPR));
            p = emit_vertex_buffer_at(p, 0, gpu_at(OFF_POS), 8u, 6u, 11u, 7u);
            p = emit_vertex_buffer_at(p, 1, gpu_at(OFF_COL), 16u, 6u, 14u, 7u);
            p = emit_vertex_buffer_at(p, 2, gpu_at(OFF_UV), 8u, 6u, 11u, 7u);
            const uint32_t user[2] = {0x0Cu, values[run]};
            p = emit(p, OP_SET_SH_REG, user, 2u);
            p = emit_primitive_type(p, 4u);
        p = emit_draw_index_auto(p, 6u);
            const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
            int have_pixels = 0;
            if (!submit_and_read(submit, bytes, px, &have_pixels)) {
                ok = 0;
                break;
            }
            if (run == 0) {
                translated_first = p2_gpu_translated_shader_count();
                hits_first = p2_gpu_translated_shader_cache_hits();
            } else if (p2_gpu_translated_shader_count() != translated_first) {
                printf("FAIL: pixel constant change translated a new module (%llu -> %llu)\n",
                       (unsigned long long)translated_first,
                       (unsigned long long)p2_gpu_translated_shader_count());
                ok = 0;
            } else if (p2_gpu_translated_shader_cache_hits() <= hits_first) {
                printf("FAIL: the second pixel-constant draw did not reuse the cache\n");
                ok = 0;
            }
            const struct probe probes[] = {
                {42, 27, 0, 0, (int)wanted[run], 12, "TL pixel user data red"},
                {160, 100, 0, 0, (int)wanted[run], 12, "centre pixel user data red"},
                {5, 5, 76, 51, 25, 3, "corner clear (pixel user data)"},
            };
            ok = check_readback(px, probes, sizeof probes / sizeof probes[0], 36000u,
                                run == 0 ? "pixel user data 1.0" : "pixel user data 0.25") && ok;
            (void)have_pixels;
        }
        if (ok)
            printf("ok: pixel user data changed red 255 -> 64 with %llu module(s), "
                   "%llu cache hit(s)\n",
                   (unsigned long long)p2_gpu_translated_shader_count(),
                   (unsigned long long)p2_gpu_translated_shader_cache_hits());
    }

    /* ---- Named render targets, target sampling, guest viewport and blend ---------------
     * The title's draw list names its colour targets through CB_COLOR0_BASE (context 0x318,
     * 256-byte units), samples them through a T# whose base is the same surface, and blends
     * with CB_BLEND0_CONTROL bit 30.  Two offscreen targets in the guest block stand in for
     * the guest's surfaces.  The guest viewport 960/960/-540/540 maps NDC to a 1920x1080
     * surface; on the 320x200 canvas the quad spans x 40..280, y 25..175 with the guest's Y
     * direction (NDC +y is the top of the canvas). */
    {
        const uint32_t OFF_TGT_A = 0x6000u;
        const uint32_t OFF_TGT_B = 0x7000u;
        const float positions[6][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f},
                                       {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
        const float colours[6][4] = {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f},
                                     {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
        const float uvs[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
        memcpy(g_block + OFF_POS, positions, sizeof positions);
        memcpy(g_block + OFF_COL, colours, sizeof colours);
        memcpy(g_block + OFF_UV, uvs, sizeof uvs);

        struct named_probe { unsigned x, y; int b, g, r, a, tol; const char *what; };
        for (int step = 0; step < 8; step++) {
            uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
            const int target_a = step == 0 || step == 1 || step == 3 || step == 5;
            /* Step 7 draws into the headless target while sampling rendered target A. */
            const uint32_t target = step == 7 ? 0u :
                                    gpu_at(target_a ? OFF_TGT_A : OFF_TGT_B);
            p = emit_target_base(p, target);
            p = emit_viewport(p, 960.0f, 960.0f, -540.0f, 540.0f);
            p = emit_blend_control(p, 0u);
            if (step == 1) {
                /* A smaller quad inside target A's drawn region. */
                const float small[6][2] = {{-0.25f, -0.25f}, {0.25f, -0.25f}, {0.25f, 0.25f},
                                           {-0.25f, -0.25f}, {0.25f, 0.25f}, {-0.25f, 0.25f}};
                memcpy(g_block + OFF_POS, small, sizeof small);
            }
            if (step == 3) {
                /* A small quad in target A's bottom-right corner. */
                const float corner[6][2] = {{0.4f, -0.6f}, {0.6f, -0.6f}, {0.6f, -0.4f},
                                            {0.4f, -0.6f}, {0.6f, -0.4f}, {0.4f, -0.4f}};
                memcpy(g_block + OFF_POS, corner, sizeof corner);
            }
            if (step == 4) {
                /* Uniform 50 % red vertex colour for the blend. */
                const float red_half[6][4] = {{1.0f, 0.0f, 0.0f, 0.5f}, {1.0f, 0.0f, 0.0f, 0.5f},
                                              {1.0f, 0.0f, 0.0f, 0.5f}, {1.0f, 0.0f, 0.0f, 0.5f},
                                              {1.0f, 0.0f, 0.0f, 0.5f}, {1.0f, 0.0f, 0.0f, 0.5f}};
                memcpy(g_block + OFF_COL, red_half, sizeof red_half);
                p = emit_blend_control(p, 0x40000504u);
            }
            if (step >= 5) {
                /* White vertex colour; step 5 paints A green, step 6 samples A into B,
                 * step 7 samples A into the headless target. */
                const float white[6][4] = {{1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                                           {1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                                           {1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
                memcpy(g_block + OFF_COL, white, sizeof white);
            }
            p = emit_program_bind(p, 0x48u, gpu_at(OFF_VS));
            p = emit_program_bind(p, 0x08u, gpu_at(OFF_PS));
            p = emit_vertex_buffer_at(p, 0, gpu_at(OFF_POS), 8u, 6u, 11u, 7u);
            p = emit_vertex_buffer_at(p, 1, gpu_at(OFF_COL), 16u, 6u, 14u, 7u);
            p = emit_vertex_buffer_at(p, 2, gpu_at(OFF_UV), 8u, 6u, 11u, 7u);
            const uint32_t tex_gpu = step == 0 ? gpu_at(OFF_TEX_C) :
                                     step == 1 ? gpu_at(OFF_TEX_B) :
                                     step == 2 ? gpu_at(OFF_TEX_A) :
                                     step == 3 ? gpu_at(OFF_TEX_C) :
                                     step == 4 ? gpu_at(OFF_TEX_C) :
                                     step == 5 ? gpu_at(OFF_TEX_B) :
                                                 gpu_at(OFF_TGT_A);
            p = emit_texture_sh(p, tex_gpu, TEX_W, TEX_H);
            p = emit_sampler_sh(p);
            p = emit_primitive_type(p, 4u);
            p = emit_draw_index_auto(p, 6u);
            const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
            int have_pixels = 0;
            if (!submit_and_read(submit, bytes, px, &have_pixels)) {
                ok = 0;
                break;
            }
            const char *labels[8] = {
                "target A first draw", "target A second draw (LOAD)",
                "separate target B", "target A retained while B drawn",
                "blended source-over into B", "target A painted green",
                "target B samples rendered target A",
                "headless target samples rendered target A"};
            if (step == 0) {
                const struct named_probe probes[] = {
                    {160, 100, 129, 0, 127, 255, 12, "centre diagonal"},
                    {42, 172, 10, 10, 245, 255, 25, "bottom-left red vertex"},
                    {5, 5, 0, 0, 0, 0, 2, "outside quad transparent"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
                size_t opaque = 0;
                for (size_t i = 0; i < W * H; i++)
                    if (px[i * 4u + 3u] > 128)
                        opaque++;
                if (opaque < 34000 || opaque > 38000) {
                    printf("FAIL [%s]: %zu opaque pixels, expected about 36000\n", labels[step],
                           opaque);
                    ok = 0;
                }
            } else if (step == 1) {
                const struct named_probe probes[] = {
                    {160, 100, 0, 0, 0, 255, 6, "centre overwritten by green-textured small quad"},
                    {42, 172, 10, 10, 245, 255, 25, "outer region kept first draw"},
                    {5, 5, 0, 0, 0, 0, 2, "outside still transparent"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
                size_t opaque = 0;
                for (size_t i = 0; i < W * H; i++)
                    if (px[i * 4u + 3u] > 128)
                        opaque++;
                if (opaque < 34000 || opaque > 38000) {
                    printf("FAIL [%s]: %zu opaque pixels, expected about 36000 (a clear between "
                           "draws would leave about 4000)\n", labels[step], opaque);
                    ok = 0;
                }
            } else if (step == 2) {
                const struct named_probe probes[] = {
                    {160, 100, 128, 0, 32, 255, 14, "B centre x texture A"},
                    {42, 172, 0, 0, 64, 255, 20, "B bottom-left red x texture A"},
                    {5, 5, 0, 0, 0, 0, 2, "B outside transparent"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
            } else if (step == 3) {
                const struct named_probe probes[] = {
                    {42, 172, 10, 10, 245, 255, 25, "A kept its own draw while B was drawn"},
                    {160, 100, 0, 0, 0, 255, 6, "A kept its second draw at centre"},
                    {5, 5, 0, 0, 0, 0, 2, "A outside transparent"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
            } else if (step == 4) {
                /* dst B centre (R32,G0,B128) blended with 50 % red: R~143, G0, B~64;
                 * top-left destination (R63,G187,B252) blended: R~159, G~94, B~126.
                 * 0x40000504 has separate_alpha_blend clear, so alpha uses the color factors
                 * (SrcAlpha, OneMinusSrcAlpha): 0.5*0.5 + 1*0.5 = 0.75 -> A191. */
                const struct named_probe probes[] = {
                    {160, 100, 64, 0, 143, 191, 16, "centre blended red over texture A"},
                    {42, 27, 126, 94, 159, 191, 24, "top-left destination colour kept under the blend"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
            } else if (step == 5) {
                const struct named_probe probes[] = {
                    {160, 100, 0, 255, 0, 255, 14, "target A painted green"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
                /* Target A read by key (what the presenter does at a flip): its extent, its
                 * pixels, and the refusal of an unknown key or a too-small buffer. */
                unsigned tw = 0, th = 0;
                static unsigned char ta[320u * 200u * 4u];
                if (!p2_gnm_gpu_target_extent(gpu_at(OFF_TGT_A), &tw, &th) || tw != W ||
                    th != H) {
                    printf("FAIL [%s]: target A extent %ux%u, expected %ux%u\n", labels[step],
                           tw, th, W, H);
                    ok = 0;
                } else if (!p2_gnm_gpu_read_target(gpu_at(OFF_TGT_A), ta, sizeof ta, &tw,
                                                   &th)) {
                    printf("FAIL [%s]: readback of target A by key failed\n", labels[step]);
                    ok = 0;
                } else {
                    const unsigned char *q = ta + ((size_t)100 * W + 160) * 4u;
                    if (!near(q[0], q[1], q[2], 0, 255, 0, 14) || abs((int)q[3] - 255) > 14) {
                        printf("FAIL [%s]: target A readback at centre read B%d G%d R%d A%d, "
                               "expected green\n", labels[step], q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
                if (p2_gnm_gpu_read_target(gpu_at(OFF_TGT_A) ^ 0x10000000u, ta, sizeof ta, &tw,
                                           &th)) {
                    printf("FAIL [%s]: readback of an unknown target succeeded\n",
                           labels[step]);
                    ok = 0;
                }
                if (p2_gnm_gpu_read_target(gpu_at(OFF_TGT_A), ta, 16u, &tw, &th)) {
                    printf("FAIL [%s]: readback into a 16-byte buffer succeeded\n",
                           labels[step]);
                    ok = 0;
                }
            } else if (step == 6) {
                const struct named_probe probes[] = {
                    {160, 100, 0, 255, 0, 255, 14, "B samples rendered target A (green)"},
                    {65, 155, 0, 0, 0, 0, 6, "A's transparent border sampled, not guest memory"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
            } else if (step == 7) {
                /* The destination is the headless target (CB_COLOR0_BASE 0) while the draw
                 * samples rendered target A: the sampled image still needs its barrier, and
                 * the readback must fall back to the headless target. */
                const struct named_probe probes[] = {
                    {160, 100, 0, 255, 0, 255, 14, "headless target samples rendered A (green)"},
                    {5, 5, 76, 51, 25, 255, 3, "headless target clear outside the quad"},
                };
                for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
                    const unsigned char *q = px + ((size_t)probes[i].y * W + probes[i].x) * 4u;
                    if (!near(q[0], q[1], q[2], probes[i].b, probes[i].g, probes[i].r,
                              probes[i].tol) || abs((int)q[3] - probes[i].a) > probes[i].tol) {
                        printf("FAIL [%s]: %s at (%u,%u) read B%d G%d R%d A%d\n", labels[step],
                               probes[i].what, probes[i].x, probes[i].y, q[0], q[1], q[2], q[3]);
                        ok = 0;
                    }
                }
            }
            if (step == 1 || step == 3) {
                memcpy(g_block + OFF_POS, positions, sizeof positions);
            }
            if (step == 7 && ok)
                printf("ok: named targets, target sampling, guest viewport and blend passed\n");
            (void)have_pixels;
        }
        /* The context registers stay written for later draws, so restore the headless
         * target and the identity blend before the test exits. */
        uint32_t *p = (uint32_t *)(g_block + OFF_CMDS);
        p = emit_target_base(p, 0u);
        p = emit_blend_control(p, 0u);
        p = emit_viewport(p, 0.0f, 0.0f, 0.0f, 0.0f);
        const uint32_t bytes = (uint32_t)((unsigned char *)p - (g_block + OFF_CMDS));
        int have_pixels = 0;
        (void)submit_and_read(submit, bytes, px, &have_pixels);
    }

    free(px);
    p2_gnm_gpu_shutdown();
    p2_heap_free(g_block);
    printf(ok ? "PASS: gnm_hle\n" : "FAILED: gnm_hle\n");
    return ok ? 0 : 1;
}
