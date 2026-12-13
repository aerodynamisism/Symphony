/* The draw classifier that hid the frame's UI layers (2026-12-09 (mq)).
 *
 * The compose path used to decide "this is an identity full-surface copy" from the *source's*
 * size alone (`sw == w && sh2 == h`). Every one of the frame's 38 UI draws samples a full-size
 * surface while drawing its own small rectangle through its own UV rectangle, so all 38 were
 * taken for whole-surface copies: the whole source was memcpy'd and the draw's own geometry,
 * UVs and tint were ignored. The picture therefore stopped at the fill layer.
 *
 * The rule now is a function of the guest's own data: an identity copy needs BOTH a quad that
 * covers the target AND UVs that span 0..1. Anything else with UVs is a textured quad.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int p2_compose_copy_kind(int quad_covers_target, int have_uv, float u0, float v0, float u1,
                         float v1);
int p2_vport_sane(float xs, float xo, float ys, float yo, unsigned tw, unsigned th);
int p2_target_was_written(const void *p);
uint64_t p2_compose_target_addr(uint32_t cb, uint32_t map_tag, int form);
int p2_compose_pair_new(uint32_t *pairs, unsigned *count, unsigned cap, uint32_t cb, uint32_t src);
int p2_compose_route(uint32_t tex_base, uint32_t color_base, int covers, int have_uv, float u0,
                     float v0, float u1, float v1);
int p2_unit_has_aperture(uint32_t unit);
uint64_t p2_unit_byte_address(uint32_t unit);
int p2_same_surface(uint32_t tex_base, uint32_t color_base);
int p2_tint_times_sample(float out[4], const float sample[4], const float tint[4]);
const void *p2_resolve_word(uint32_t word, uint64_t len);
int p2_texel_sample(unsigned dfmt, unsigned tile, const uint8_t *surf, unsigned w, unsigned h,
                    int x, int y, float out[4]);
void p2_target_note(const void *p);
int p2_compose_quad_covers(const float *x, const float *y, unsigned n, unsigned w, unsigned h);
unsigned p2_prim_quad_count(unsigned prim, unsigned nverts);
unsigned p2_prim_quad_start(unsigned prim, unsigned k);
int p2_prim_quad_from_six(const float *x, const float *y, unsigned n);
unsigned p2_vertex_window_first(uint32_t indx_offset);
int p2_head_window_allowed(uint32_t tsharp);
int p2_texel_writes(int textured, int blend, float texel_alpha);

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
            return 1;                                                              \
        }                                                                          \
    } while (0)

#define IDENTITY 1
#define QUAD 2
#define NONE 0

/* A draw's vertices divide into quads by its primitive type. The title screen's atlas draws carry 6
 * and 12 vertices (measured (ni)); whether their strips are batches of small quads or one quad plus
 * something else is the open question, and these two functions are the arithmetic side of it. */
static int test_prim_quad_split(void)
{
    /* a triangle strip of 6 vertices holds 2 quads at a stride of two */
    CHECK(p2_prim_quad_count(3u, 6u) == 2u);
    CHECK(p2_prim_quad_start(3u, 0u) == 0u);
    CHECK(p2_prim_quad_start(3u, 1u) == 2u);
    /* a 12-vertex strip holds 5 */
    CHECK(p2_prim_quad_count(3u, 12u) == 5u);
    CHECK(p2_prim_quad_start(3u, 4u) == 8u);
    /* a triangle list of 8 vertices holds 2 quads at a stride of four */
    CHECK(p2_prim_quad_count(2u, 8u) == 2u);
    CHECK(p2_prim_quad_start(2u, 1u) == 4u);
    /* a fan counts like a strip */
    CHECK(p2_prim_quad_count(4u, 6u) == 2u);
    /* fewer than four vertices is no quad at all */
    CHECK(p2_prim_quad_count(3u, 3u) == 0u);
    CHECK(p2_prim_quad_count(2u, 3u) == 0u);
    return 0;
}

/* A six-record triangle list whose records name only four positions is one quad, not two
 * triangles: records 4 and 5 begin the next quad and belong to another layer (2026-12-11 (de)).
 * The guest's front-end composite writes exactly this, and painting it as a list left the
 * bottom-right half of every composite draw black. */
static int test_quad_from_six(void)
{
    const float quad_x[6] = {0.0f, 1920.0f, 0.0f, 1920.0f, 0.0f, 1920.0f};
    const float quad_y[6] = {0.0f, 0.0f, 1080.0f, 1080.0f, 0.0f, 0.0f};
    CHECK(p2_prim_quad_from_six(quad_x, quad_y, 6u) == 1);
    /* the same corners in another order are still one quad */
    const float ord_x[6] = {1920.0f, 0.0f, 1920.0f, 0.0f, 0.0f, 1920.0f};
    const float ord_y[6] = {1080.0f, 1080.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    CHECK(p2_prim_quad_from_six(ord_x, ord_y, 6u) == 1);
    /* six records naming six positions are a real triangle list, not a quad */
    const float six_x[6] = {0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
    const float six_y[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    CHECK(p2_prim_quad_from_six(six_x, six_y, 6u) == 0);
    /* five distinct corners plus one repeat is not a quad either */
    const float five_x[6] = {0.0f, 1920.0f, 0.0f, 1920.0f, 10.0f, 0.0f};
    CHECK(p2_prim_quad_from_six(five_x, quad_y, 6u) == 0);
    /* only four records, or none, are not this shape */
    CHECK(p2_prim_quad_from_six(quad_x, quad_y, 4u) == 0);
    CHECK(p2_prim_quad_from_six(NULL, quad_y, 6u) == 0);
    return 0;
}

/* The draw's own vertex window (2026-12-11 (df)). `VGT_INDX_OFFSET` is the base vertex index, so a
 * sane value is the window and a word this port misread is the buffer head. `shadPS4`
 * `src/video_core/renderer_vulkan/vk_rasterizer.cpp:151` passes it as the unindexed draw's
 * firstVertex, which is why the draw path and the route classification must both use it. */
/* Whether a draw whose own window carries no UV rect may take the shared head scaffold as its
 * geometry (2026-12-12 (im)). The head is a *copy's* geometry - a full-target quad over a whole
 * surface - so only a draw that samples a surface the presented frame is built from may take it.
 * Draw #19579 samples the 4096x4096 atlas and took the head, which painted the entire page over the
 * presented composite; the test pins that it no longer can. */
static int test_head_window(int head_allowed(uint32_t))
{
    CHECK(head_allowed(0x01f9bf80u) == 1);  /* the surface the chain fills */
    CHECK(head_allowed(0x01f88900u) == 1);  /* the composite the chain reads */
    CHECK(head_allowed(0x01fc7680u) == 1);  /* the flip buffer */
    CHECK(head_allowed(0x01e61380u) == 0);  /* the 4096x4096 atlas page */
    CHECK(head_allowed(0u) == 0);
    return 0;
}

static int test_vertex_window(void)
{
    CHECK(p2_vertex_window_first(0u) == 0u);
    CHECK(p2_vertex_window_first(328u) == 328u);
    CHECK(p2_vertex_window_first(333u) == 333u);
    /* a word that is not an index is not a window: the head is read instead */
    CHECK(p2_vertex_window_first(0xFFFFFFF0u) == 0u);
    CHECK(p2_vertex_window_first(4096u) == 0u);
    return 0;
}

/* The UV sub-rectangle mapping (2026-12-11 (df)). A sprite draw names its own UV rectangle inside
 * the atlas; only a quad that covers the target AND samples the whole page 0..1 is a copy of the
 * page. Pinning both sides keeps the classification that decides "copy or quad" from drifting back
 * to "the source is as large as the target, so it must be a copy". */
static int test_uv_subrect(void)
{
    const uint32_t atlas = 0x01e61380u, cb = 0x01f9bf80u;
    /* a sprite: its own rect inside the page, so it is a textured quad even when its quad happens
     * to cover the target */
    CHECK(p2_compose_copy_kind(0, 1, 0.2084f, 0.3226f, 0.3730f, 0.4224f) == QUAD);
    CHECK(p2_compose_copy_kind(1, 1, 0.2084f, 0.3226f, 0.3730f, 0.4224f) == QUAD);
    CHECK(p2_compose_route(atlas, cb, 0, 1, 0.2084f, 0.3226f, 0.3730f, 0.4224f) == QUAD);
    CHECK(p2_compose_route(atlas, cb, 1, 1, 0.2084f, 0.3226f, 0.3730f, 0.4224f) == QUAD);
    /* the whole page over the whole target is the copy shape */
    CHECK(p2_compose_copy_kind(1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == IDENTITY);
    /* and the route sends it through the sampler unless it samples its own target */
    CHECK(p2_compose_route(atlas, cb, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == QUAD);
    CHECK(p2_compose_route(cb, cb, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == IDENTITY);
    /* no UVs and no covered target is neither */
    CHECK(p2_compose_copy_kind(0, 0, 0.0f, 0.0f, 0.0f, 0.0f) == NONE);
    return 0;
}

/* Texel coverage (2026-12-11 (dg), re-checked (jc)). An unblended textured draw covers only the
 * texels its own texture marks as covered; a blend writes the whole texel, alpha included. (jc)
 * measured the opposite rule - write every texel, as the hardware does - and it moves the title's
 * black fraction 0.11 % -> 0.00 % but costs 3x the flip rate (57 -> 20 flips/s), because a
 * full-target texture quad then writes all 2,073,600 pixels; the frame's black corners are fixed by
 * the head placement instead, so this rule stays as (dg) set it. */
static int test_texel_alpha(void)
{
    /* an alpha-0 texel of an unblended textured draw is not painted */
    CHECK(p2_texel_writes(1, 0, 0.0f) == 0);
    /* any covered texel is */
    CHECK(p2_texel_writes(1, 0, 1.0f / 255.0f) == 1);
    CHECK(p2_texel_writes(1, 0, 1.0f) == 1);
    /* a blend writes the whole texel, its alpha is the blend factor */
    CHECK(p2_texel_writes(1, 1, 0.0f) == 1);
    /* an untextured draw has no texel to test */
    CHECK(p2_texel_writes(0, 0, 0.0f) == 1);
    CHECK(p2_texel_writes(0, 1, 0.0f) == 1);
    return 0;
}

extern int p2_blend_enabled_word(uint32_t blend_control);
extern int p2_write_is_idempotent(int blend, int source_opaque);

static int test_write_idempotent(void)
{
    /* unblended: the source replaces the destination, so any repeat is the same bytes */
    CHECK(p2_write_is_idempotent(0, 0) == 1);
    CHECK(p2_write_is_idempotent(0, 1) == 1);
    /* SrcAlpha over a fully opaque source is the source bytes: a repeat is exact */
    CHECK(p2_write_is_idempotent(1, 1) == 1);
    /* SrcAlpha over a partly transparent source composites over its own result: not a repeat */
    CHECK(p2_write_is_idempotent(1, 0) == 0);
    return 0;
}

static int test_blend_enable(void)
{
    /* CB_BLEND0_CONTROL's enable bit is bit 30 (shadPS4 `regs_color.h:44`): the UI's own word
     * 0x40000504 is enable + SrcAlpha + OneMinusSrcAlpha. */
    CHECK(p2_blend_enabled_word(0x40000504u) == 1);
    /* bit 0 is `color_src_factor`'s low bit, not the enable: a word with only bit 0 is off */
    CHECK(p2_blend_enabled_word(0x00000001u) == 0);
    CHECK(p2_blend_enabled_word(0x00000000u) == 0);
    /* disable_rop3 is bit 31 and does not enable blending */
    CHECK(p2_blend_enabled_word(0x80000000u) == 0);
    /* enable without any other field */
    CHECK(p2_blend_enabled_word(0x40000000u) == 1);
    return 0;
}

int main(void)
{
    /* A real full-surface copy: the quad covers the target and the UVs span the whole source. */
    CHECK(p2_compose_copy_kind(1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == IDENTITY);
    CHECK(p2_compose_copy_kind(1, 1, -0.0001f, 0.0f, 1.0001f, 1.0f) == IDENTITY);

    /* The defect: the source is full-size, the UVs span it, but the quad covers a sub-rect.
     * This must be a textured quad, not a whole-surface copy. */
    CHECK(p2_compose_copy_kind(0, 1, 0.0f, 0.0f, 1.0f, 1.0f) == QUAD);
    /* A full-target quad that samples a sub-rect of the source is a textured quad too. */
    CHECK(p2_compose_copy_kind(1, 1, 0.25f, 0.25f, 0.75f, 0.75f) == QUAD);
    /* A sub-rect quad sampling a sub-rect (the ordinary UI sprite). */
    CHECK(p2_compose_copy_kind(0, 1, 0.1f, 0.2f, 0.3f, 0.4f) == QUAD);

    /* No texture at all (2026-12-09 (ms)): the frame's fill draw has no T#, so it is not a copy of
     * anything and must never reach the identity branch - the source read needs a texture and used
     * to return before any executor saw the draw, which left the surface the whole chain samples at
     * zero. A draw with no UV is executed as its own solid fill of its vertex colour. */
    CHECK(p2_compose_copy_kind(1, 0, 0.0f, 0.0f, 1.0f, 1.0f) == NONE);

    /* No UV attribute: not a textured draw. The caller keeps its own path. */
    CHECK(p2_compose_copy_kind(1, 0, 0.0f, 0.0f, 1.0f, 1.0f) == NONE);
    CHECK(p2_compose_copy_kind(0, 0, 0.0f, 0.0f, 1.0f, 1.0f) == NONE);

    /* Quad coverage is read from the transformed corners, not from a size comparison. */
    {
        const float fx[4] = {0.0f, 1920.0f, 0.0f, 1920.0f};
        const float fy[4] = {0.0f, 0.0f, 1080.0f, 1080.0f};
        CHECK(p2_compose_quad_covers(fx, fy, 4, 1920, 1080) == 1);
    }
    {
        /* The quadrant a collapsed transform produced before the constant fetch was read. */
        const float qx[4] = {0.0f, 960.0f, 0.0f, 960.0f};
        const float qy[4] = {540.0f, 540.0f, 1080.0f, 1080.0f};
        CHECK(p2_compose_quad_covers(qx, qy, 4, 1920, 1080) == 0);
    }
    {
        /* The 4-pixel strip the UI draws traced to (2026-12-09 (mr)): the guest's own vertex data
         * puts every corner at x 0..2 and y 0..1080, so the quad covers no target and must not be
         * taken for a whole-surface copy whatever the source's size is. */
        const float sx[4] = {-2.0f, 2.0f, -2.0f, 2.0f};
        const float sy[4] = {-542.0f, -542.0f, 538.0f, 538.0f};
        CHECK(p2_compose_quad_covers(sx, sy, 4, 1920, 1080) == 0);
        CHECK(p2_compose_copy_kind(0, 1, 0.0f, 0.0f, 1.0f, 1.0f) == QUAD);
    }
    {
        /* Two corners missing have to be a refusal, not a coincidental match. */
        const float x[3] = {0.0f, 0.0f, 0.0f};
        const float y[3] = {0.0f, 0.0f, 0.0f};
        CHECK(p2_compose_quad_covers(x, y, 0, 1920, 1080) == 0);
        CHECK(p2_compose_quad_covers(x, y, 3, 1920, 1080) == 0);
    }

    {
        /* The viewport words the front-end's content draws carry (2026-12-09 (mt)): 0xc0016900 and
         * 0x000001e0 decode as -2.02 and 2.7e-43, which are buffer addresses, not a viewport. They
         * have to be refused so the target-covering mapping is used; the guest's own full-screen
         * pass (960/960, -540/540 for 1920x1080) has to be accepted. */
        CHECK(p2_vport_sane(-2.02203f, 2.72623e-43f, 0.0f, -2.03845f, 1920, 1080) == 0);
        CHECK(p2_vport_sane(960.0f, 960.0f, -540.0f, 540.0f, 1920, 1080) == 1);
        CHECK(p2_vport_sane(128.0f, 128.0f, -128.0f, 128.0f, 1920, 1080) == 1);
        CHECK(p2_vport_sane(0.0f, 0.0f, 0.0f, 0.0f, 1920, 1080) == 0);
    }

    {
        /* A surface the guest cleared to (0,0,0) is written but all zero (2026-12-09 (mu)): the byte
         * probe called it empty and refused the copy into 0x01f88900 forever. The registry is the
         * honest record of a write. */
        static int surface_dummy;
        CHECK(p2_target_was_written(&surface_dummy) == 0);
        p2_target_note(&surface_dummy);
        CHECK(p2_target_was_written(&surface_dummy) == 1);
    }

    {
        /* The sampled-texture contract (2026-12-09 (mw)): a BC3 block that carries a colour must
         * decode to it, and a block of zeros must decode to black. Without both cases the stage
         * could lose every sampled colour and still look green. */
        static uint8_t white[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0x00, 0x00, 0, 0, 0, 0};
        static uint8_t black[16] = {0};
        float t[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(p2_texel_sample(37, 0, white, 4, 4, 0, 0, t) == 1);
        CHECK(t[0] > 0.9f && t[1] > 0.9f && t[2] > 0.9f);
        CHECK(p2_texel_sample(37, 0, black, 4, 4, 0, 0, t) == 1);
        CHECK(t[0] == 0.0f && t[1] == 0.0f && t[2] == 0.0f);
    }

    {
        /* The PS4 texture tile order (2026-12-09 (nf), from peggle2-nx's lib/conv/ptx.js): an
         * 8x8-block tile holds its blocks in Morton order. A white block written at block (8, 0) of
         * a 128x32-texel surface is the first block of the second tile, so it decodes at texel
         * (32, 0), which the linear walk would put at byte 128. This pins the walk, so a decode that
         * drifts back to a linear or a 4x4-block micro tile fails here rather than in a frame. */
        enum { BW = 32, BH = 8, TEXELS_W = BW * 4, TEXELS_H = BH * 4 };
        static uint8_t surf[BW * BH * 16];
        static const uint8_t white_block[16] = {255, 255, 0, 0, 0, 0, 0, 0,
                                                0xff, 0xff, 0x00, 0x00, 0, 0, 0, 0};
        float t[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        memcpy(surf + 64u * 16u, white_block, 16u); /* tile 1, Morton index 0 */
        CHECK(p2_texel_sample(37, 13, surf, TEXELS_W, TEXELS_H, 32, 0, t) == 1);
        CHECK(t[0] > 0.9f && t[1] > 0.9f && t[2] > 0.9f);
        CHECK(p2_texel_sample(37, 13, surf, TEXELS_W, TEXELS_H, 4, 0, t) == 1);
        CHECK(t[0] == 0.0f && t[1] == 0.0f && t[2] == 0.0f);
        /* And the tile walk is not the linear one: block (8, 0) is not at byte 128. */
        CHECK(surf[128] == 0);
    }

    {
        /* Resolution equivalence (2026-12-09 (my)): the same GPU word must give the same memory
         * whatever length the caller asks for. This machine has no guest extent at these words, so
         * the check is that every length agrees with every other length, null or not. */
        static const uint64_t lens[5] = {1ull, 0x1000ull, 0x10000ull, 0x100000ull, 0x1000000ull};
        static const uint32_t words[3] = {0x1e61380u, 0x1e71380u, 0x1f9bf80u};
        for (unsigned w = 0; w < 3u; w++) {
            const void *first = p2_resolve_word(words[w], lens[0]);
            for (unsigned i = 1; i < 5u; i++)
                CHECK(p2_resolve_word(words[w], lens[i]) == first);
        }
    }

    {
        /* Copy versus sample, and the tint multiply, pinned against a non-black sample (pass na). */
        CHECK(p2_same_surface(0x1f88900u, 0x1f88900u) == 1);
        CHECK(p2_same_surface(0x1e71380u, 0x1f88900u) == 0);
        CHECK(p2_same_surface(0x1e61380u, 0x1f9bf80u) == 0);
        {
            const float sample[4] = {0.8f, 0.4f, 0.2f, 1.0f};
            const float tint[4] = {0.5f, 0.5f, 0.5f, 1.0f};
            float out[4];
            CHECK(p2_tint_times_sample(out, sample, tint) == 1);
            CHECK(fabsf(out[0] - 0.4f) < 1e-6f && fabsf(out[1] - 0.2f) < 1e-6f &&
                  fabsf(out[2] - 0.1f) < 1e-6f && fabsf(out[3] - 1.0f) < 1e-6f);
            /* A path that returned the sample unmultiplied would fail here. */
            CHECK(fabsf(out[0] - sample[0]) > 1e-6f);
            {
                const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                float same[4];
                CHECK(p2_tint_times_sample(same, sample, white) == 1);
                CHECK(fabsf(same[0] - sample[0]) < 1e-6f && fabsf(same[2] - sample[2]) < 1e-6f);
            }
        }
    }

    {
        /* The aperture rule (pass nc): the atlas and flip-buffer bases the guest binds shift into bit
         * 32 and must be masked to the pool address, or the sampler reads an empty page. */
        CHECK(p2_unit_has_aperture(0x01e71380u) == 1);
        CHECK(p2_unit_byte_address(0x01e71380u) == 0xe7138000ull);
        CHECK(p2_unit_has_aperture(0x01fc7680u) == 1);
        CHECK(p2_unit_byte_address(0x01fc7680u) == 0xfc768000ull);
        CHECK(p2_unit_has_aperture(0x0abcdefu) == 0);
    }

    {
        /* Layer and coverage discrimination (pass ne): the composite chain is two full-surface blits,
         * 0x1f88900 <- 0x1f9bf80 and back. Neither may take the identity copy, or the layer that
         * supplies the colour is replaced by a stale surface. */
        CHECK(p2_compose_route(0x1f9bf80u, 0x1f9bf80u, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == 1);
        CHECK(p2_compose_route(0x1f9bf80u, 0x1f88900u, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == 2);
        CHECK(p2_compose_route(0x1f88900u, 0x1f9bf80u, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == 2);
        CHECK(p2_compose_route(0x1e61380u, 0x1f9bf80u, 1, 1, 0.0f, 0.0f, 1.0f, 1.0f) == 2);
        CHECK(p2_compose_route(0x0u, 0x1f9bf80u, 0, 0, 0.0f, 0.0f, 0.0f, 0.0f) == 0);
    }

    {
        /* The colour-target address form (pass cc). `CB_COLOR0_BASE` is a 256-byte unit, and the
         * mapping tag is stored apart from the descriptor word, so the address a draw names is
         * `(word << 8) | tag`, tried first; the word as given is the fallback. The shift must not
         * wrap in 32 bits, because a unit near the top of the aperture would then name the bottom
         * of the pool and the surface would stay empty while the draw reported a target. */
        CHECK(p2_compose_target_addr(0x01f88900u, 0u, 0) == 0x1f8890000ull);
        CHECK(p2_compose_target_addr(0x01f9bf80u, 0u, 0) == 0x1f9bf8000ull);
        CHECK(p2_compose_target_addr(0x01f88900u, 0x1u, 0) == 0x1f8890001ull);
        CHECK(p2_compose_target_addr(0x12345678u, 0u, 0) == 0x1234567800ull);
        CHECK(p2_compose_target_addr(0xffffffffu, 0u, 0) == 0xffffffff00ull);
        CHECK(p2_compose_target_addr(0x01f88900u, 0x2u, 1) == 0x01f88900ull);
        CHECK(p2_compose_target_addr(0u, 0u, 0) == 0ull);
    }

    {
        /* The pair inventory (pass ce). The whole-run count is what says whether any draw samples
         * an atlas, so a pair must never be reported twice and a full table must not write past its
         * end. Both properties are checked here, plus that two pairs which differ only in the
         * texture are kept apart. */
        uint32_t pairs[8] = {0};
        unsigned n = 0;
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01f88900u, 0x01f9bf80u) == 1);
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01f88900u, 0x01f9bf80u) == 0);
        CHECK(n == 1u);
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01f9bf80u, 0x01f88900u) == 1);
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01fc7680u, 0x01f9bf80u) == 1);
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01fb1600u, 0x01f88900u) == 1);
        CHECK(n == 4u);
        CHECK(p2_compose_pair_new(pairs, &n, 4u, 0x01e61380u, 0x01f9bf80u) == 0);
        CHECK(n == 4u);
        CHECK(p2_compose_pair_new(NULL, &n, 4u, 1u, 2u) == 0);
    }

    if (test_prim_quad_split() != 0)
        return 1;
    if (test_quad_from_six() != 0)
        return 1;
    if (test_uv_subrect() != 0)
        return 1;
    if (test_texel_alpha() != 0)
        return 1;
    if (test_blend_enable() != 0)
        return 1;
    if (test_write_idempotent() != 0)
        return 1;
    if (test_head_window(p2_head_window_allowed) != 0)
        return 1;
    if (test_vertex_window() != 0)
        return 1;

    printf("compose_quad: all checks passed\n");
    return 0;
}
