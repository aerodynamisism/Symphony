/* The composition's atlas-decode slicing rule: the guest's 4096x4096 BC3 atlas took 137.9 ms to
 * decode, which is eight frames of stall inside one presenting frame (docs/BOOTLOG.md (bj)). The
 * decode is therefore spread over frames: at most one slice per frame, and each slice stops when its
 * own budget is spent so the slice cannot become the stall it exists to prevent. Both halves of the
 * rule are functions of their inputs, so they are checked here without a 16 MiB texture. */
#include "runtime/modules.h"

#include <stdio.h>

static int failures;

static void expect(const char *what, int got, int want)
{
    if (got == want)
        return;
    fprintf(stderr, "FAIL %s: got %d, want %d\n", what, got, want);
    failures++;
}

int main(void)
{
    /* A new frame is the gate: the guest flipped since the last slice. */
    expect("flipped, no time passed", p2_compose_slice_allowed(501, 500, 1000.0, 999.0), 1);
    expect("flipped a long time ago", p2_compose_slice_allowed(9000, 8999, 60000.0, 0.0), 1);
    /* No flip: the slice waits for the frame interval, so one frame pays for one slice at most. */
    expect("no flip, same instant", p2_compose_slice_allowed(500, 500, 1000.0, 1000.0), 0);
    expect("no flip, most of the interval", p2_compose_slice_allowed(500, 500, 1016.6, 1000.0), 0);
    /* The wall clock is the fallback: a guest that is not flipping (a loading stall) must not stop
     * the decode forever. */
    expect("no flip, interval passed", p2_compose_slice_allowed(500, 500, 1016.7, 1000.0), 1);
    expect("no flip, interval long passed", p2_compose_slice_allowed(500, 500, 1200.0, 1000.0), 1);

    /* The slice's own budget: it keeps decoding while it has budget, and stops when it runs out. */
    expect("nothing spent, 2 ms budget", p2_compose_slice_more(0.0, 2.0), 1);
    expect("half spent", p2_compose_slice_more(1.0, 2.0), 1);
    expect("budget reached", p2_compose_slice_more(2.0, 2.0), 0);
    expect("over budget", p2_compose_slice_more(2.4, 2.0), 0);
    /* A large budget restores the single-shot decode for a comparison; it still stops. */
    expect("large budget, still spending", p2_compose_slice_more(10.0, 1000.0), 1);
    if (failures) {
        fprintf(stderr, "compose slice: %d failure(s)\n", failures);
        return 1;
    }
    printf("compose slice: one slice per frame, bounded by its own budget\n");
    return 0;
}
