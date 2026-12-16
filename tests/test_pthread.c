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

#include <pthread.h>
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

/* pthread_cond_timedwait takes an absolute CLOCK_REALTIME timespec, unlike the
 * kernel's scePthreadCondTimedwait(usec). The guest builds the timespec in
 * DecompressionThreadProc, so the two entry points must not share one handler. */
#define NID_PTHREAD_COND_TIMEDWAIT 0xDBB6C08222663A1Dull
#define NID_PTHREAD_COND_SIGNAL 0xD8C3B2FAB51FBA14ull
#define NID_COND_INIT 0xD13C959383122EDDull
#define NID_COND_DESTROY 0x4575EA8B80AD17CCull
#define NID_MUTEX_INIT 0x726A3544862F6BDAull
#define NID_MUTEX_LOCK 0xF542B5BCB6507EDEull
#define NID_MUTEX_UNLOCK 0xB67DD5943D211BADull
#define NID_MUTEX_DESTROY 0xD8E7F47FEDE68611ull
#define PS4_ETIMEDOUT 60

static void *cond_signaler(void *arg)
{
    struct timespec nap = {0, 100000000}; /* 100 ms: later than the 20 ms deadline */
    nanosleep(&nap, NULL);
    const p2_hle_export *sig = p2_hle_lookup("libScePosix", NID_PTHREAD_COND_SIGNAL);
    if (sig)
        sig->fn((uint64_t)(uintptr_t)arg, 0, 0, 0, 0, 0);
    return NULL;
}

static void test_posix_cond_timedwait(void)
{
    const p2_hle_export *tw = p2_hle_lookup("libScePosix", NID_PTHREAD_COND_TIMEDWAIT);
    const p2_hle_export *ci = p2_hle_lookup("libScePosix", NID_COND_INIT);
    const p2_hle_export *cd = p2_hle_lookup("libScePosix", NID_COND_DESTROY);
    const p2_hle_export *mi = p2_hle_lookup("libkernel", NID_MUTEX_INIT);
    const p2_hle_export *ml = p2_hle_lookup("libkernel", NID_MUTEX_LOCK);
    const p2_hle_export *mu = p2_hle_lookup("libkernel", NID_MUTEX_UNLOCK);
    const p2_hle_export *md = p2_hle_lookup("libkernel", NID_MUTEX_DESTROY);
    CHECK(tw && ci && cd && mi && ml && mu && md);
    if (!tw || !ci || !cd || !mi || !ml || !mu || !md)
        return;
    CHECK(strcmp(tw->name, "pthread_cond_timedwait") == 0);

    uint64_t cond = 0, mutex = 0;
    CHECK(ci->fn((uint64_t)(uintptr_t)&cond, 0, 0, 0, 0, 0) == 0);
    CHECK(mi->fn((uint64_t)(uintptr_t)&mutex, 0, 0, 0, 0, 0) == 0);
    CHECK(ml->fn((uint64_t)(uintptr_t)&mutex, 0, 0, 0, 0, 0) == 0);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, cond_signaler, (void *)(uintptr_t)&cond) == 0);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 20000000; /* 20 ms */
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    uint64_t t0 = now_us();
    uint64_t rc = tw->fn((uint64_t)(uintptr_t)&cond, (uint64_t)(uintptr_t)&mutex,
                         (uint64_t)(uintptr_t)&deadline, 0, 0, 0);
    uint64_t waited = now_us() - t0;
    CHECK(rc == PS4_ETIMEDOUT);
    CHECK(waited >= 15000);   /* the deadline was honoured (20 ms, not an immediate return) */
    CHECK(waited < 90000);    /* and it did not wait for the 100 ms signal */
    pthread_join(th, NULL);

    CHECK(mu->fn((uint64_t)(uintptr_t)&mutex, 0, 0, 0, 0, 0) == 0);
    CHECK(md->fn((uint64_t)(uintptr_t)&mutex, 0, 0, 0, 0, 0) == 0);
    CHECK(cd->fn((uint64_t)(uintptr_t)&cond, 0, 0, 0, 0, 0) == 0);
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

    test_posix_cond_timedwait();

    if (failures) {
        fprintf(stderr, "test_pthread: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pthread: ok\n");
    return 0;
}
