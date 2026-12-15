/* The scripted-input overlay (`src/runtime/modules/p2input.c`), driven by a measured record.
 *
 * The step list is the one a real guest run used (`out/logs/gx2.log`, `P2_PAD_SCRIPT=
 * "7000:4000,7400:0,12000:4000,12400:0,..."`): a Cross press at 7.0 s, released at 7.4 s, a second
 * press at 12.0 s, released at 12.4 s. The times below are the ones that run printed
 * (`scripted input at 7006/7400/12313/13612 ms`) and the read numbers it reported
 * (`guest read #421 buttons 0x4000`, `#445 0x0000`, `#540 0x4000`).
 *
 * The rules under test are the two the overlay exists for: a press is held until a read reports
 * it, and a press a read has reported is not applied a second time.
 */

#include "runtime/modules.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "input_script: FAILED: %s (line %d)\n", what, __LINE__);               \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define US(ms) ((uint64_t)(ms) * 1000ull)

int main(void)
{
    p2_input_script s;
    memset(&s, 0, sizeof(s));

    /* The measured spec, parsed with the parser the pad module uses. */
    unsigned n = p2_input_parse(&s, "7000:4000,7400:0,12000:4000,12400:0");
    CHECK(n == 4, "four steps parse");
    CHECK(s.steps[0].ms == 7000 && s.steps[0].mask == 0x4000u, "step 0 is Cross at 7000 ms");
    CHECK(s.steps[1].ms == 7400 && s.steps[1].mask == 0u, "step 1 is the release at 7400 ms");
    CHECK(s.steps[2].ms == 12000 && s.steps[2].mask == 0x4000u, "step 2 is Cross at 12000 ms");
    CHECK(s.steps[3].ms == 12400 && s.steps[3].mask == 0u, "step 3 is the release at 12400 ms");

    /* A malformed spec stops at the bad field; the good prefix still counts. */
    p2_input_script bad;
    memset(&bad, 0, sizeof(bad));
    CHECK(p2_input_parse(&bad, "100:1,nonsense") == 1, "a malformed field ends the parse");
    CHECK(p2_input_parse(&bad, "") == 0, "an empty spec has no steps");

    /* Optional stick axes: `ms:mask:lx:ly[:rx:ry]`, decimal 0..255 clamped, 128 centered. */
    p2_input_script axes;
    memset(&axes, 0, sizeof(axes));
    CHECK(p2_input_parse(&axes, "1000:4000:0:128,2000:0:128:64:300:0") == 2,
          "two steps with axes parse");
    CHECK(axes.axis_enabled == 1u, "axis-enabled spec is flagged");
    CHECK(axes.steps[0].lx == 0u && axes.steps[0].ly == 128u && axes.steps[0].rx == 128u &&
              axes.steps[0].ry == 128u,
          "left stick step stores lx/ly and centers right stick");
    CHECK(axes.steps[1].lx == 128u && axes.steps[1].ly == 64u && axes.steps[1].rx == 255u &&
              axes.steps[1].ry == 0u,
          "second step stores both sticks and clamps 300 to 255");
    CHECK(s.axis_enabled == 0u, "a button-only spec leaves axes untouched");
    uint8_t ax[4] = {1, 2, 3, 4};
    p2_input_begin(&axes, US(1000));
    CHECK(p2_input_time_axes(&axes, US(1000 + 999), ax) == 1, "axes are enabled before the first step");
    CHECK(ax[0] == 128u && ax[1] == 128u && ax[2] == 128u && ax[3] == 128u,
          "centered before the first step");
    CHECK(p2_input_time_axes(&axes, US(1000 + 1000), ax) == 1, "axes apply at the first step");
    CHECK(ax[0] == 0u && ax[1] == 128u && ax[2] == 128u && ax[3] == 128u,
          "left stick applies at 1000 ms");
    CHECK(p2_input_time_axes(&axes, US(1000 + 2000), ax) == 1, "axes advance at the second step");
    CHECK(ax[0] == 128u && ax[1] == 64u && ax[2] == 255u && ax[3] == 0u,
          "second step axes apply at 2000 ms");
    CHECK(p2_input_time_axes(&s, US(1000 + 7000), ax) == 0, "button-only spec reports no axes");

    p2_input_begin(&s, US(1000));
    CHECK(p2_input_elapsed_ms(&s, US(1000)) == 0, "elapsed is zero at the start");
    CHECK(p2_input_elapsed_ms(&s, US(500)) == 0, "an earlier clock does not go negative");

    /* Read-only time view for the system dialog's pad poll: the latest step at or before the
     * time, and a release clears it without any guest read. */
    CHECK(p2_input_time_mask(&s, US(1000 + 6999)) == 0, "time view is empty before the first step");
    CHECK(p2_input_time_mask(&s, US(1000 + 7006)) == 0x4000u, "time view holds the press");
    CHECK(p2_input_time_mask(&s, US(1000 + 7405)) == 0, "time view clears on the release step");
    CHECK(s.held == -1 && s.seen == 0, "the time view changes no script state");
    CHECK(p2_input_time_mask(&s, US(1000 + 12313)) == 0x4000u, "time view holds the second press");
    CHECK(p2_input_time_mask(&s, US(1000 + 12401)) == 0, "time view clears on the second release");

    int holding = 0;
    /* Before the first step: nothing, and nothing held yet. */
    uint32_t m = p2_input_mask(&s, US(1000 + 6999), &holding);
    CHECK(m == 0 && holding == -1, "no overlay before the first step");
    CHECK(p2_input_changed(&s, m) == 1, "the first mask is a change");
    CHECK(p2_input_changed(&s, m) == 0, "the same mask is not a change");

    /* The press: 7006 ms is what the run printed. */
    m = p2_input_mask(&s, US(1000 + 7006), &holding);
    CHECK(m == 0x4000u && holding == -1, "the press applies at its time");
    CHECK(p2_input_changed(&s, m) == 1, "the press is a change");

    /* A read reports it: it stops being "held for the guest". */
    p2_input_report(&s, 0x4000u);
    CHECK((s.seen & 1u) != 0, "the press step is marked reported");
    CHECK(s.held == -1, "nothing is held once a read reported the press");

    /* The release at 7400 ms, as the run printed. */
    m = p2_input_mask(&s, US(1000 + 7404), &holding);
    CHECK(m == 0 && holding == -1, "the release clears the overlay");
    CHECK(p2_input_changed(&s, m) == 1, "the release is a change");

    /* The second press, measured at 12313 ms: it is delivered, which the guest's own read #540
     * reported. This is the case that matters - the front end needs a second press. */
    m = p2_input_mask(&s, US(1000 + 12313), &holding);
    CHECK(m == 0x4000u, "the second press applies");
    CHECK(p2_input_changed(&s, m) == 1, "the second press is a change");
    p2_input_report(&s, 0x4000u);

    /* A press whose window falls between two reads is held, not lost. Time 17,000 ms is past
     * every step, so the script asks for no button; step 2 has been reported, so the first
     * unreported press is none - the overlay is 0. */
    m = p2_input_mask(&s, US(1000 + 17000), &holding);
    CHECK(m == 0 && holding == -1, "a reported press is not held again");

    /* A press whose window has passed without a read is dropped once the script's next step is due:
     * the release the script asked for wins. This is the (gp) fix - before it, the release of the
     * 12,400 ms step printed at 13,612 ms in a real run. */
    p2_input_script late_release;
    memset(&late_release, 0, sizeof(late_release));
    p2_input_parse(&late_release, "7000:4000,7400:0");
    p2_input_begin(&late_release, 0);
    m = p2_input_mask(&late_release, US(7100), &holding);
    CHECK(m == 0x4000u && holding == -1, "the press applies normally inside its own window");
    m = p2_input_mask(&late_release, US(9000), &holding);
    CHECK(m == 0x4000u && holding == 0, "a missed press is delivered once as a pulse");
    m = p2_input_mask(&late_release, US(9001), &holding);
    CHECK(m == 0 && holding == -1, "the next call honours the script's release");

    /* A press step with no release after it is held until a read reports it: that is the case the
     * hold rule exists for. */
    p2_input_script late;
    memset(&late, 0, sizeof(late));
    p2_input_parse(&late, "300:4000,3400:0");
    p2_input_begin(&late, 0);
    m = p2_input_mask(&late, US(9000), &holding);
    CHECK(m == 0x4000u && holding == 0, "a press no read reported is held for the next call");
    CHECK(p2_input_changed(&late, m) == 1, "the held press is a change");
    m = p2_input_mask(&late, US(9001), &holding);
    CHECK(m == 0, "the pulse is delivered once, then the release applies");
    CHECK(late.held == -1, "nothing is held after the pulse");

    if (g_failures) {
        fprintf(stderr, "input_script: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("input_script: ok\n");
    return 0;
}
