/* The composition's atlas-cache rule: an atlas decoded to nothing is cached as empty, and the only
 * reason to decode it again is that the guest has since written bytes into its memory. Decoding a
 * 4096x4096 atlas costs ~1.7 s, so the retry is also rate-limited to one attempt every three
 * seconds, which is what keeps a not-yet-loaded texture from costing the presenting path. */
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
    /* No bytes in the texture memory: never retry, however long it has been. */
    expect("empty memory, first call", p2_compose_should_retry_empty_atlas(0, 0.0, -1.0e9), 0);
    expect("empty memory, long after", p2_compose_should_retry_empty_atlas(0, 60000.0, 0.0), 0);
    /* Bytes are there but the last attempt is recent: wait for the interval. */
    expect("bytes, inside the interval", p2_compose_should_retry_empty_atlas(1, 1000.0, 0.0), 0);
    expect("bytes, just before the interval", p2_compose_should_retry_empty_atlas(1, 2999.0, 0.0), 0);
    /* Bytes and the interval has passed: retry. */
    expect("bytes, at the interval", p2_compose_should_retry_empty_atlas(1, 3000.0, 0.0), 1);
    expect("bytes, well past the interval", p2_compose_should_retry_empty_atlas(1, 90000.0, 100.0),
           1);
    /* The first opportunity after start-up, when nothing was ever attempted. */
    expect("bytes, never attempted", p2_compose_should_retry_empty_atlas(1, 5.0, 0.0), 0);
    if (failures) {
        fprintf(stderr, "compose cache: %d failure(s)\n", failures);
        return 1;
    }
    printf("compose cache: the empty-atlas retry rule holds\n");
    return 0;
}
