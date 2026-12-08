/* scePthreadMutexTimedlock: the timeout is a real deadline and the lock is only
 * reported owned when it was taken.
 *
 * Before this test the export was answered by the unimplemented path, which
 * returns 0 - success - without acquiring anything, so the guest believed it held
 * a lock the other thread still held. This walks the two states the argument
 * allows: a wait that must expire (the lock stays held by this thread, so the
 * acquisition cannot succeed) and a wait that must succeed once the lock is free,
 * including the zero-timeout form.
 */
#include "runtime/modules.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures;

#define CHECK(cond)                                                                                 \
    do {                                                                                            \
        if (!(cond)) {                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                             \
        }                                                                                           \
    } while (0)

/* scePthreadMutexTimedlock, named from the image's own NID (GPCS4
 * GPCS4/SceModules/SceLibkernel/sce_libkernel_export.cpp:130). */
#define NID_MUTEX_TIMEDLOCK 0x21A7C8D8FC5C3E74ull
/* The kernel error the guest compares against (docs/MODULES.md, event queue). */
#define SCE_KERNEL_ERROR_ETIMEDOUT 0x8002003Cull

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

int main(void)
{
    const p2_hle_export *e = p2_hle_lookup("libkernel", NID_MUTEX_TIMEDLOCK);
    CHECK(e != NULL);
    if (!e) {
        fprintf(stderr, "test_pthread: scePthreadMutexTimedlock is not registered\n");
        return 1;
    }
    CHECK(strcmp(e->name, "scePthreadMutexTimedlock") == 0);

    uint64_t obj = 0;
    const p2_hle_export *init = p2_hle_lookup("libkernel", 0x726A3544862F6BDAull);
    const p2_hle_export *lock = p2_hle_lookup("libkernel", 0xF542B5BCB6507EDEull);
    const p2_hle_export *unlock = p2_hle_lookup("libkernel", 0xB67DD5943D211BADull);
    CHECK(init && lock && unlock);
    if (!init || !lock || !unlock)
        return 1;

    /* The guest object is keyed by its own address, so a zeroed word is a valid
     * fresh object (docs/MODULES.md, "Threads"). */
    CHECK(init->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0) == 0);
    CHECK(lock->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0) == 0);

    /* Held by this thread: a timed attempt must not report success. */
    uint64_t t0 = now_us();
    uint64_t rc = e->fn((uint64_t)(uintptr_t)&obj, 20000, 0, 0, 0, 0);
    uint64_t waited = now_us() - t0;
    CHECK(rc == SCE_KERNEL_ERROR_ETIMEDOUT);
    CHECK(waited >= 20000);   /* it really waited out the deadline */
    CHECK(waited < 500000);   /* and did not over-wait by a visible margin */

    /* Zero timeout on a held lock is still a refusal, immediately. */
    t0 = now_us();
    rc = e->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0);
    CHECK(rc == SCE_KERNEL_ERROR_ETIMEDOUT);
    CHECK(now_us() - t0 < 20000);

    /* Released: the same call takes it and the unlock that follows proves it. */
    CHECK(unlock->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0) == 0);
    CHECK(e->fn((uint64_t)(uintptr_t)&obj, 1000000, 0, 0, 0, 0) == 0);
    CHECK(unlock->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0) == 0);

    const p2_hle_export *destroy = p2_hle_lookup("libkernel", 0xD8E7F47FEDE68611ull);
    CHECK(destroy && destroy->fn((uint64_t)(uintptr_t)&obj, 0, 0, 0, 0, 0) == 0);

    if (failures) {
        fprintf(stderr, "test_pthread: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pthread: ok\n");
    return 0;
}
