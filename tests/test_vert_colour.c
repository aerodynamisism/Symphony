/* When the guest's own vertex colour wins over the pixel program's coefficient.
 *
 * Measured 2026-12-12 (ij): the front end declares each draw's colour in attribute 2 and uses it as
 * a fade. The crisp copy of a title sprite carries white, the echo beside it carries a lower alpha,
 * and honouring that colour is what brings the presented frame to the reference's statistics
 * (median 1,367 colours against 1,361, ratio 0.996, 8 of 8 dumped flips lit, where forcing the
 * coefficient left 5 of 8 lit at 1,055). The single exception is the shared head scaffold's opaque
 * black, which declares no colour of its own and must keep the program coefficient - forcing it
 * painted every frame black (measured (hb)).
 */
#include <stdio.h>

int p2_vertex_colour_wins(const float c[4]);

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            return 1;                                                              \
        }                                                                          \
    } while (0)

int main(void)
{
    /* The crisp copy: white opaque, nothing to fade. */
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    CHECK(p2_vertex_colour_wins(white) == 1);

    /* The echo: the guest's own faint declaration. This is the case the fix restores. */
    const float faint[4] = {1.0f, 1.0f, 1.0f, 0.25f};
    CHECK(p2_vertex_colour_wins(faint) == 1);
    const float faint_dark[4] = {0.0f, 0.0f, 0.0f, 0.25f};
    CHECK(p2_vertex_colour_wins(faint_dark) == 1);

    /* A tinted draw keeps its colour too. */
    const float tinted[4] = {0.2f, 0.4f, 0.8f, 1.0f};
    CHECK(p2_vertex_colour_wins(tinted) == 1);

    /* The shared head scaffold: opaque black, no declaration of its own. */
    const float scaffold[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    CHECK(p2_vertex_colour_wins(scaffold) == 0);
    const float scaffold_over[4] = {0.0f, 0.0f, 0.0f, 2.0f};
    CHECK(p2_vertex_colour_wins(scaffold_over) == 0);

    /* No attribute at all: the program's coefficient stands. */
    CHECK(p2_vertex_colour_wins(NULL) == 0);

    fprintf(stderr, "test_vert_colour: ok\n");
    return 0;
}
