/* The guest's clip rectangle: decode, intersection, and the empty case.
 *
 * Measured 2026-12-12 (ik): the port read PA_SC_GENERIC_SCISSOR at context registers 0x190/0x191 and
 * PA_SC_SCREEN_SCISSOR at 0x00/0x01, and neither pair is those registers. The context census
 * (`P2_GPU_CTXREGS=1`) shows the guest writes 0x00C = 0 and 0x00D = 0x04380780, the full surface
 * (0,0)-(1920,1080); 0x090/0x091 and 0x094/0x095 are never written and 0x2D5 (the viewport scissor
 * enable) is 0. The rule that decodes a pair is pinned here: the field width, the intersection of two
 * rectangles, and the empty written rectangle that discards the draw (measured (bt)).
 */
#include <stdint.h>
#include <stdio.h>

enum { P2_CLIP_NONE = 0, P2_CLIP_APPLY = 1, P2_CLIP_EMPTY = 2 };
struct p2_rect {
    int x0, y0, x1, y1;
};

int p2_clip_fold(struct p2_rect *r, int enabled, uint32_t tl, uint32_t br, unsigned bits);

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            return 1;                                                              \
        }                                                                          \
    } while (0)

int main(void)
{
    struct p2_rect r;

    /* The guest's own screen scissor: 0,0 to 1920,1080, 16-bit fields. */
    r = (struct p2_rect){0, 0, 0, 0};
    CHECK(p2_clip_fold(&r, 1, 0x00000000u, 0x04380780u, 16u) == P2_CLIP_APPLY);
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 1920 && r.y1 == 1080);

    /* A pair the guest never wrote clips nothing, whatever it holds. */
    r = (struct p2_rect){0, 0, 0, 0};
    CHECK(p2_clip_fold(&r, 0, 0x00000000u, 0x04380780u, 16u) == P2_CLIP_NONE);
    CHECK(p2_clip_fold(&r, 0, 0x00000000u, 0x00000000u, 16u) == P2_CLIP_NONE);

    /* A written empty rectangle discards the draw. */
    CHECK(p2_clip_fold(&r, 1, 0x00000000u, 0x00000000u, 16u) == P2_CLIP_EMPTY);
    /* ... also when only one axis is empty. */
    CHECK(p2_clip_fold(&r, 1, 0x00000000u, 0x04380000u, 16u) == P2_CLIP_EMPTY);

    /* Two applied rectangles intersect: the second one cannot widen the first. */
    r = (struct p2_rect){0, 0, 0, 0};
    CHECK(p2_clip_fold(&r, 1, 0x00000000u, 0x04380780u, 16u) == P2_CLIP_APPLY);
    CHECK(p2_clip_fold(&r, 1, 0x00640064u, 0x02BC0320u, 16u) == P2_CLIP_APPLY);
    CHECK(r.x0 == 100 && r.y0 == 100 && r.x1 == 800 && r.y1 == 700);
    /* A rectangle that lies outside contributes nothing it should not: the first still bounds. */
    CHECK(p2_clip_fold(&r, 1, 0x00000000u, 0x04380780u, 16u) == P2_CLIP_APPLY);
    CHECK(r.x0 == 100 && r.y0 == 100 && r.x1 == 800 && r.y1 == 700);

    /* The 15-bit pairs mask their high bit (the viewport pair carries a disable bit there). */
    r = (struct p2_rect){0, 0, 0, 0};
    CHECK(p2_clip_fold(&r, 1, 0x80000000u, 0x82D003C0u, 15u) == P2_CLIP_APPLY);
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 960 && r.y1 == 720);

    /* A bad field width is refused rather than shifting by 32. */
    r = (struct p2_rect){0, 0, 0, 0};
    CHECK(p2_clip_fold(&r, 1, 0u, 0u, 0u) == P2_CLIP_NONE);
    CHECK(p2_clip_fold(NULL, 1, 0u, 0u, 16u) == P2_CLIP_NONE);

    fprintf(stderr, "test_clip_rect: ok\n");
    return 0;
}
