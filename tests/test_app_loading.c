/* Unit test for the app's loading edge rule (pass cj).
 *
 * The rule names which way the app's loading pair (0x6ee / 0x6ef) moved, because a sample taken
 * after the byte was cleared must not read as "the load never finished": the tail of
 * FinishLoadThreadProc writes 0x101 there once, and 0x4039c1aa clears the low byte again.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

int p2_app_loading_edge(unsigned before, unsigned after);

static void test_rule(void)
{
    /* Nothing moved: no line, whatever the value. */
    CHECK(p2_app_loading_edge(0u, 0u) == 0);
    CHECK(p2_app_loading_edge(0x101u, 0x101u) == 0);
    CHECK(p2_app_loading_edge(0x100u, 0x100u) == 0);

    /* The load finishing is the one store at 0x40179012: both bytes become 1. */
    CHECK(p2_app_loading_edge(0u, 1u) == 1);
    CHECK(p2_app_loading_edge(0u, 0x101u) == 1);
    CHECK(p2_app_loading_edge(0x100u, 0x101u) == 1);

    /* The loaded byte being cleared at 0x4039c1aa is the other direction, not a finish. */
    CHECK(p2_app_loading_edge(1u, 0u) == 2);
    CHECK(p2_app_loading_edge(0x101u, 0u) == 2);
    CHECK(p2_app_loading_edge(0x101u, 0x100u) == 2);

    /* Any other movement is reported as neither, so it cannot be read as either one. */
    CHECK(p2_app_loading_edge(0u, 0x100u) == 3);
    CHECK(p2_app_loading_edge(0x100u, 0x200u) == 3);
    CHECK(p2_app_loading_edge(0x101u, 0x201u) == 3);
    /* A high-byte-only move on an already loaded pair is not a finish either. */
    CHECK(p2_app_loading_edge(0x1u, 0x101u) == 3);
}

int main(void)
{
    test_rule();
    if (failures) {
        fprintf(stderr, "app_loading: %d check(s) failed\n", failures);
        return 1;
    }
    printf("app_loading: ok\n");
    return 0;
}
