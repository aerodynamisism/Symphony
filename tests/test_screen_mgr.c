/* Unit test for the screen-manager transition rule (pass cf).
 *
 * The rule decides whether the gate instrument reads the pending screen or the current one. It
 * exists because a null pending pointer was reported as a stuck transition at state -1 with a
 * timer of 0, and that reading became the live lead of a whole pass.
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

int p2_screen_mgr_transitioning(uint64_t pending, uint64_t current);

static void test_rule(void)
{
    /* Nothing pending: not a transition, however the current screen looks. */
    CHECK(p2_screen_mgr_transitioning(0ull, 0ull) == 0);
    CHECK(p2_screen_mgr_transitioning(0ull, 0x55ff4ca697e0ull) == 0);
    /* Pending and already installed: the manager has finished, not started. */
    CHECK(p2_screen_mgr_transitioning(0x55ff4ca697e0ull, 0x55ff4ca697e0ull) == 0);
    /* A different screen pending is a transition. */
    CHECK(p2_screen_mgr_transitioning(0x55ff4ca697e0ull, 0x55ff4c48ad50ull) == 1);
    CHECK(p2_screen_mgr_transitioning(0x1ull, 0ull) == 1);
    /* The pointer's high half matters: two pointers are equal only when every bit is. */
    CHECK(p2_screen_mgr_transitioning(0x55ff4ca697e0ull, 0x55ff4ca697e1ull) == 1);
}

int main(void)
{
    test_rule();
    if (failures) {
        fprintf(stderr, "screen_mgr: %d check(s) failed\n", failures);
        return 1;
    }
    printf("screen_mgr: all checks passed\n");
    return 0;
}
