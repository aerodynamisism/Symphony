/* The front manager's wait budget.
 *
 * The guest's own module begin (`0x402ecff0`) needs two things the guest's own per-frame code builds:
 * the module object and the loading record the realm resolves (`0x402df5d0(realm, 0x40c19318)`). The
 * port waits for both for a bounded number of flips. Measured 2026-12-13: the module wait used 200
 * flips, while the record lookup gave up on the first 0 (`out/logs/hi1.log`); this test holds the one
 * policy both now use.
 */

#include "runtime/modules.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "front_retry: FAILED: %s (line %d)\n", what, __LINE__);                  \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

int main(void)
{
    /* The measured budget: flips 0..199 wait, flip 200 gives up. */
    CHECK(p2_front_wait(0, 200) == 1, "the first flip waits");
    CHECK(p2_front_wait(199, 200) == 1, "the last flip inside the budget waits");
    CHECK(p2_front_wait(200, 200) == 0, "the flip at the budget gives up");
    CHECK(p2_front_wait(1000, 200) == 0, "a later flip also gives up");
    CHECK(p2_front_wait(0, 0) == 0, "a zero budget never waits");
    CHECK(p2_front_wait(0, 1) == 1 && p2_front_wait(1, 1) == 0, "a budget of one waits once");
    return g_failures ? 1 : (printf("front_retry: ok\n"), 0);
}
