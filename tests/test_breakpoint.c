/* Address-precise guest breakpoint configuration.
 *
 * The default remains the historical one-shot probe. A positive decimal cap opts into bounded
 * single-step/re-arm reporting; malformed input must never turn a diagnostic into an unbounded log.
 */
#include "boot/boot.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "breakpoint: FAILED: %s (line %d)\n", what, __LINE__);               \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

int main(void)
{
    CHECK(p2_break_hit_cap(NULL) == 1, "an unset cap preserves one-shot behaviour");
    CHECK(p2_break_hit_cap("") == 1, "an empty cap preserves one-shot behaviour");
    CHECK(p2_break_hit_cap("0") == 1, "zero does not mean unbounded");
    CHECK(p2_break_hit_cap("-1") == 1, "a negative cap is rejected");
    CHECK(p2_break_hit_cap("junk") == 1, "non-numeric input is rejected");
    CHECK(p2_break_hit_cap("2junk") == 1, "a numeric prefix is not a valid cap");
    CHECK(p2_break_hit_cap("2") == 2, "a positive cap is per address");
    CHECK(p2_break_hit_cap("8") == 8, "the publish/detach probe allows eight reports");
    CHECK(p2_break_hit_cap("1024") == 1024, "the explicit upper bound is accepted");
    CHECK(p2_break_hit_cap("1025") == 1024, "reports are bounded at 1024 per address");
    CHECK(p2_break_hit_cap("999999999999999999999999") == 1,
          "an overflowing cap falls back to the safe default");
    return g_failures ? 1 : (printf("breakpoint: ok\n"), 0);
}
