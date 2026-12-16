/* libkernel game-code calls.
 *
 * The game reaches the kernel through libkernel's C wrappers. On a PC the same
 * operations exist as pthreads and POSIX clocks, so the implementations here are
 * that: a mutex the guest holds is a host pthread mutex, which is what keeps a
 * guest thread blocked where the game expects it to block.
 *
 * Only the exports the trace actually names are here (docs/BOOTLOG.md,
 * docs/MODULES.md). Nothing is guessed: a libkernel import that is not in this
 * table answers 0 and the run reports it, which is the "unknown" status rather
 * than a silent fabrication.
 */
#include "runtime/modules.h"
#include "runtime/runtime.h"
#include "boot/boot.h"
#include <unistd.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <semaphore.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>

/* The game passes the address of its own ScePthreadMutexattr / ScePthreadMutex
 * object, not the address of a pointer: scePthreadMutexattrInit() and
 * scePthreadMutexattrSettype() are called with the same stack address
 * 0x207fff08 (docs/BOOTLOG.md). So the guest object is one machine word that
 * holds our host-side pointer, and every entry point dereferences it. Treating
 * the argument as a `void **` out-parameter instead made destroy() free a stack
 * address, which glibc reports as "free(): invalid pointer". */
typedef struct {
    int type; /* SCE_PTHREAD_MUTEX_* as scePthreadMutexattrSettype received it */
} p2_mutexattr;

typedef struct {
    pthread_mutex_t m;
} p2_mutex;

/* The guest object is dereferenced, so its address has to be guest memory. A
 * value that is not (2026-12-04: `scePthreadMutexLock(0x55a518db0120)` from a
 * guest thread, where 0x55a5... is one of this runtime's own blocks) means the
 * caller passed a stale or borrowed value; report it once per kind and treat the
 * object as absent instead of faulting inside the HLE. */
static int guest_object(uint64_t addr, const char *who)
{
    if (p2_hle_guest_writable(addr, sizeof(void *)))
        return 1;
    static unsigned reported;
    if (reported < 8) {
        fprintf(stderr, "[hle] %s(0x%llx): object address is not guest memory\n", who,
                (unsigned long long)addr);
        reported++;
    }
    return 0;
}

static p2_mutexattr *attr_of(uint64_t guest_attr)
{
    if (!guest_attr || !guest_object(guest_attr, "scePthreadMutexattr"))
        return NULL;
    return *(p2_mutexattr **)(uintptr_t)guest_attr;
}

/* Guest mutex objects are keyed by their own address. The previous version kept
 * the created mutex pointer inside the guest word and remembered it in a fixed
 * 256-entry array; past 256 mutexes that array stopped recording, mutex_of()
 * answered NULL, and unlock() then returned 0 without unlocking while lock()
 * (which creates) still took the lock — a self-deadlock. The 2026-12-05 run sits
 * in exactly that at guest 0x70263c, and the same stale-pointer class faulted at
 * an unmapped address under the diagnostic switch. An address-keyed table has no
 * fixed cap and does not depend on the guest word being writable. */
typedef struct p2_mutex_slot {
    uint64_t addr;
    p2_mutex *m;
    struct p2_mutex_slot *next;
} p2_mutex_slot;

#define P2_MUTEX_BUCKETS 1024
static p2_mutex_slot *g_mutex_slots[P2_MUTEX_BUCKETS];
static pthread_mutex_t g_mutex_table_lock = PTHREAD_MUTEX_INITIALIZER;

static p2_mutex_slot **slot_bucket(uint64_t addr)
{
    return &g_mutex_slots[(size_t)((addr >> 5) % P2_MUTEX_BUCKETS)];
}

/* caller holds g_mutex_table_lock */
static p2_mutex_slot *slot_find_locked(uint64_t addr)
{
    for (p2_mutex_slot *s = *slot_bucket(addr); s; s = s->next)
        if (s->addr == addr)
            return s;
    return NULL;
}

/* Record `m` as the mutex for `addr`, dropping any mutex a previous destroy left
 * there. Caller owns `m` on failure. */
/* Adopts m for addr and returns the mutex the table now holds for that address.
 *
 * When the address already has one it is *kept*, not replaced: a second thread that
 * gets here while the first is blocked inside pthread_cond_wait would otherwise
 * destroy a mutex that is in use and every later signal would take a different one -
 * the guest's wait then never returns (the one-flip stall measured on some runs). A
 * re-init of the same address reuses the existing mutex, which is the state the guest
 * expects anyway. */
static p2_mutex *mutex_adopt(uint64_t addr, p2_mutex *m)
{
    pthread_mutex_lock(&g_mutex_table_lock);
    p2_mutex_slot *old = slot_find_locked(addr);
    if (old && old->m) {
        pthread_mutex_unlock(&g_mutex_table_lock);
        return old->m;
    }
    if (old) {
        old->m = m;
        pthread_mutex_unlock(&g_mutex_table_lock);
        return m;
    }
    p2_mutex_slot *s = calloc(1, sizeof(*s));
    if (!s) {
        pthread_mutex_unlock(&g_mutex_table_lock);
        return NULL;
    }
    s->addr = addr;
    s->m = m;
    s->next = *slot_bucket(addr);
    *slot_bucket(addr) = s;
    pthread_mutex_unlock(&g_mutex_table_lock);
    return m;
}

static p2_mutex *mutex_of(uint64_t guest_mutex)
{
    if (!guest_mutex)
        return NULL;
    pthread_mutex_lock(&g_mutex_table_lock);
    p2_mutex_slot *s = slot_find_locked(guest_mutex);
    p2_mutex *m = s ? s->m : NULL;
    pthread_mutex_unlock(&g_mutex_table_lock);
    return m;
}

/* `recursive` costs nothing when the guest never re-enters the lock, while a
 * normal mutex self-deadlocks if it does, so an object whose attribute this
 * runtime never saw is made recursive. */
static p2_mutex *mutex_create_for(uint64_t addr, int recursive)
{
    p2_mutex *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, recursive ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
    int rc = pthread_mutex_init(&m->m, &ma);
    pthread_mutexattr_destroy(&ma);
    if (rc != 0) {
        free(m);
        return NULL;
    }
    p2_mutex *canon = mutex_adopt(addr, m);
    if (!canon) {
        pthread_mutex_destroy(&m->m);
        free(m);
        return NULL;
    }
    if (canon != m) {
        /* The address already had a mutex; this one was never used or published. */
        pthread_mutex_destroy(&m->m);
        free(m);
    }
    return canon;
}

static p2_mutex *mutex_get_or_create(uint64_t guest_mutex, const char *who)
{
    p2_mutex *m = mutex_of(guest_mutex);
    if (m || !guest_mutex)
        return m;
    static unsigned reported;
    if (reported < 8) {
        fprintf(stderr,
                "[hle] %s(0x%llx) on an object this runtime never created; treating it as a fresh "
                "recursive mutex\n", who, (unsigned long long)guest_mutex);
        reported++;
    }
    return mutex_create_for(guest_mutex, 1);
}

static uint64_t h_mutexattr_init(uint64_t out, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!out)
        return EINVAL;
    *(void **)(uintptr_t)out = NULL; /* nothing allocated until a type is set */
    return 0;
}

static uint64_t h_mutexattr_settype(uint64_t attr, uint64_t type, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!attr)
        return EINVAL;
    p2_mutexattr *a = attr_of(attr);
    if (!a) {
        a = calloc(1, sizeof(*a));
        if (!a)
            return ENOMEM;
        *(p2_mutexattr **)(uintptr_t)attr = a;
    }
    a->type = (int)type;
    return 0;
}

static uint64_t h_mutexattr_destroy(uint64_t attr, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!attr)
        return EINVAL;
    void **slot = (void **)(uintptr_t)attr;
    free(*slot);
    *slot = NULL;
    return 0;
}

static uint64_t h_mutex_init(uint64_t out, uint64_t attr, uint64_t name, uint64_t d, uint64_t e,
                             uint64_t f)
{
    (void)name; (void)d; (void)e; (void)f;
    if (!out)
        return EINVAL;
    p2_mutex *m = calloc(1, sizeof(*m));
    if (!m)
        return ENOMEM;
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    p2_mutexattr *a = attr_of(attr);
    int type = a ? a->type : 0;
    /* SCE_PTHREAD_MUTEX_RECURSIVE is 2 and SCE_PTHREAD_MUTEX_ERRORCHECK is 0 on
     * the PS4; a Wwise or RakNet lock that is taken twice must not deadlock, so
     * the recursive type has to survive the translation. */
    if (type == 2)
        pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    else
        pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_NORMAL);
    int rc = pthread_mutex_init(&m->m, &ma);
    pthread_mutexattr_destroy(&ma);
    if (rc != 0) {
        free(m);
        return (uint64_t)rc;
    }
    p2_mutex *canon = mutex_adopt(out, m);
    if (!canon) {
        pthread_mutex_destroy(&m->m);
        free(m);
        return ENOMEM;
    }
    if (canon != m) {
        pthread_mutex_destroy(&m->m);
        free(m);
    }
    return 0;
}

static uint64_t h_mutex_lock(uint64_t mutex, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                             uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_mutex *m = mutex_get_or_create(mutex, "scePthreadMutexLock");
    if (!m)
        return EINVAL;
    return (uint64_t)pthread_mutex_lock(&m->m);
}

static uint64_t h_mutex_unlock(uint64_t mutex, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_mutex *m = mutex_of(mutex);
    if (!m)
        return 0; /* unlocking a lock nobody took is not an error here */
    return (uint64_t)pthread_mutex_unlock(&m->m);
}

static uint64_t h_mutex_trylock(uint64_t mutex, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_mutex *m = mutex_of(mutex);
    if (!m)
        return EINVAL;
    return (uint64_t)pthread_mutex_trylock(&m->m);
}

/* scePthreadMutexTimedlock(mutex, usec): take the lock, waiting at most `usec`
 * microseconds.
 *
 * This export was answered by the unimplemented path, which returns 0 - so a
 * guest that reached the timeout branch was told it held a lock it had never
 * taken, and the code it guards then ran concurrently with the real owner. The
 * argument is a relative duration (ChonkyStation4
 * OS/Libraries/Kernel/pthread/mutex.cpp:55 builds a deadline from it; Ryty
 * core/libs/prx/libkernel/Pthread/src/Mutex.cpp:175 uses
 * `TimedWait::DeadlineNanos(usec)`), and the acquisition is a trylock loop rather
 * than `pthread_mutex_timedlock()` because a PS4 normal mutex has no owner and
 * glibc's timed variant is undefined for that type: the loop ends on the deadline
 * whatever the mutex type is. Expiry reports the kernel's own error number,
 * 0x8002003C, which is the ETIMEDOUT this file already uses for the event queue
 * and which the guest compares against instead of a host errno.
 */
static uint64_t h_mutex_timedlock(uint64_t mutex, uint64_t usec, uint64_t c, uint64_t d,
                                  uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_mutex *m = mutex_get_or_create(mutex, "scePthreadMutexTimedlock");
    if (!m)
        return EINVAL;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    const uint64_t deadline = (uint64_t)start.tv_sec * 1000000ull +
                              (uint64_t)(start.tv_nsec / 1000) + usec;
    for (;;) {
        int rc = pthread_mutex_trylock(&m->m);
        if (rc == 0)
            return 0;
        if (rc != EBUSY)
            return (uint64_t)rc;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const uint64_t at = (uint64_t)now.tv_sec * 1000000ull + (uint64_t)(now.tv_nsec / 1000);
        if (at >= deadline)
            return 0x8002003Cull; /* SCE_KERNEL_ERROR_ETIMEDOUT */
        /* Sleep the remainder, never longer than a millisecond, so a lock released
         * by another thread is noticed promptly without spinning on this host. */
        uint64_t left = deadline - at;
        if (left > 1000)
            left = 1000;
        struct timespec nap = {0, (long)(left * 1000ull)};
        nanosleep(&nap, NULL);
    }
}

static uint64_t h_mutex_destroy(uint64_t mutex, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!mutex)
        return EINVAL;
    p2_mutex *m = NULL;
    pthread_mutex_lock(&g_mutex_table_lock);
    p2_mutex_slot **pp = slot_bucket(mutex);
    while (*pp) {
        if ((*pp)->addr == mutex) {
            p2_mutex_slot *s = *pp;
            *pp = s->next;
            m = s->m;
            free(s);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_mutex_table_lock);
    if (!m)
        return 0; /* destroying a mutex nobody created is not an error */
    pthread_mutex_destroy(&m->m);
    free(m);
    return 0;
}

static uint64_t h_exit(uint64_t status, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_runtime_request_exit((int)status);
    return 0;
}

/* sceKernelGetProcessTime(void), NID 0xE09DAC5099AE1D94.
 *
 * The API answers the time that has passed **since the process started**, in microseconds, and the
 * port answered raw CLOCK_MONOTONIC instead - the time since the machine booted, which on this host
 * was about 34 hours when a run began. Every guest timer that compares an absolute process time
 * against this answer - the engine's own frame clock, job and network timeouts - therefore started
 * from a value a console never hands out, and a guest that stores `now` and later asks `now - stored`
 * was the only shape that still worked.
 *
 * Ryty's reference kernel does it the way the API defines it (`Time.cpp:143`,
 * `sceKernelGetProcessTime = (GetMonotonicNanos() - GetStartNanos()) / 1000`), so the port now
 * subtracts the clock it read when the first guest call arrived (`sceKernelGetProcessTimeCounter`,
 * shadPS4's `steady_clock` static, uses the same shape). `pthread_once` makes the base one value for
 * every guest thread, and the subtraction cannot go backwards because both reads are CLOCK_MONOTONIC. */
static struct timespec p2_process_time_base;
static pthread_once_t p2_process_time_once = PTHREAD_ONCE_INIT;
static void p2_process_time_capture(void) { clock_gettime(CLOCK_MONOTONIC, &p2_process_time_base); }
static uint64_t h_get_process_time(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                   uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct timespec ts;
    pthread_once(&p2_process_time_once, p2_process_time_capture);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
    const uint64_t base = (uint64_t)p2_process_time_base.tv_sec * 1000000ull +
                          (uint64_t)(p2_process_time_base.tv_nsec / 1000);
    const uint64_t v = now >= base ? now - base : 0;
    /* Proof for the log that the guest reads a process-relative value: the first call and the
     * 10000th, which a console answers near 0 s and near the run's own span (before (lq) the first
     * was the machine's uptime). Two lines per run. */
    static _Atomic unsigned long calls;
    const unsigned long n = atomic_fetch_add(&calls, 1ul) + 1ul;
    if (n == 1ul || n == 10000ul)
        fprintf(stderr, "[hle] sceKernelGetProcessTime: call #%lu answers %.3f s\n", n,
                (double)v / 1e6);
    return v;
}

static uint64_t h_usleep(uint64_t usec, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    /* The guest asks to sleep for a duration and the firmware sleeps for all of it. `nanosleep` with
     * a NULL remainder returns as soon as a signal arrives, which hands the caller a shorter sleep
     * than it asked for: the title's notification thread (`0x403a040f`, 100 ms) and its engine tick
     * (`0x642eed`, 10 ms) are the two loops that would then spin faster than the console's and drift
     * away from the frame clock. Finish the requested time, the way the reference does (shadPS4
     * `src/core/libraries/kernel/time.cpp`, `sceKernelUsleep` -> `usleep`). */
    struct timespec ts = {(time_t)(usec / 1000000ull), (long)((usec % 1000000ull) * 1000ull)};
    while (nanosleep(&ts, &ts) == -1) {
        /* interrupted: `ts` now holds the remaining time, sleep again */
    }
    return 0;
}

/* Direct memory: the physical pages the guest's own allocator carves its heaps
 * out of.
 *
 * Measured at guest 0x3ae011..0x3ae071 (2026-12-04): the engine asks
 * `sceKernelGetDirectMemorySize()`, allocates `r12` bytes (0x7d000000 after the
 * 256 KiB rounding at 0x3ae01d) with 2 MiB alignment, then maps exactly that
 * ranage and keeps the address it gets back as its heap base. All three imports
 * answered 0, and the two of them that write through an out-pointer never wrote
 * one: the physical offset stayed the 0 the caller had cleared and the mapped
 * address stayed 0 too, so the allocator's base was 0 and the first glyph copy
 * went to `0x7ffffbc` (0x8000000 - 0x44), which faulted at 0x3a6993.
 *
 * The port has no physical memory to hand out, so this is a reservation the host
 * backs lazily: a PROT_READ|PROT_WRITE mapping with MAP_NORESERVE, which only
 * costs pages as the guest touches them. The size is a port budget, not a console
 * constant; it has to cover the 0x7d000000 the game asks for.
 *
 * The pools are per `memoryType`, which is why one budget would not do: the
 * engine's first heap takes 128 MiB of type 0 ("OrbisHeapWBOnion" in its own
 * failure message) and its second takes the whole pool minus 48 MiB of another
 * type (0x7d000000, measured at 0x3ae030). Sharing one reservation made that
 * second allocation fail and the heap was never set up. */
#define P2_DIRECT_MEMORY_SIZE 0x80000000ull /* 2 GiB per pool, lazily backed */
#define P2_DIRECT_ALIGN_MIN 0x4000ull
#define P2_DIRECT_TYPES 8u
#define P2_KERNEL_ERROR_ENOMEM 0x8002000Cull
/* The Orbis error codes this section returns, in the same 0x8002_xxxx family as the
 * ENOMEM above (error number in the low bits).
 * EACCES is what sceKernelVirtualQuery answers for an address that is not mapped, which
 * is the reference implementation's own answer (shadPS4 memory/kernel.cpp:442). */
#define P2_KERNEL_ERROR_EACCES 0x80020002ull
#define P2_KERNEL_ERROR_EFAULT 0x8002000Eull
#define P2_KERNEL_ERROR_EINVAL 0x80020016ull

typedef struct {
    uint8_t *base;
    uint64_t next; /* first free offset in the reservation */
    /* The extent the guest actually mapped out of this pool, so a GPU virtual
     * address can be bounds-checked against real bytes rather than the whole
     * 2 GiB reservation. */
    uint64_t mapped;
} p2_direct_pool;

static p2_direct_pool g_direct_pool[P2_DIRECT_TYPES];
static void direct_region_add_ex(uint64_t host, uint64_t len, int kind);

/* One record per allocation, because a mapping names its offset but not its pool:
 * every pool starts at offset 0, so an offset alone cannot say which one. */
typedef struct {
    uint64_t offset, length, type;
    int used;
} p2_direct_block;

#define P2_DIRECT_BLOCKS 32u
static p2_direct_block g_direct_blocks[P2_DIRECT_BLOCKS];
static pthread_mutex_t g_direct_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_direct_reports; /* capped trace of the three direct-memory calls */
#define P2_DIRECT_REPORT_CAP 24
/* Allocation bookkeeping for the GPU memory probes: how many allocations the guest
 * made and how many bytes it has handed out of each pool. `next` alone cannot show
 * that (it only moves forward), and P2_GPU_MEMSCAN needs the totals to tell "the
 * engine never allocated a texture" from "it allocated and never filled it". */
static unsigned long g_direct_alloc_calls;
static unsigned long g_direct_map_calls;
static unsigned long g_direct_block_failures;

static p2_direct_pool *direct_pool(uint64_t memory_type)
{
    if (memory_type >= P2_DIRECT_TYPES)
        memory_type = 0;
    p2_direct_pool *pool = &g_direct_pool[memory_type];
    if (pool->base)
        return pool;
    /* The pool is reserved at a fixed address: the guest receives this pointer and truncates it to
     * the 32-bit words its descriptors carry, so a placement chosen by the kernel (ASLR) makes those
     * words name a different offset in every run and a probe of the same word read different bytes.
     * A fixed reservation removes that: the same guest word denotes the same bytes in every run. When
     * the fixed address is unavailable the reservation falls back to kernel placement and says so,
     * because the words are then only run-local. */
    const uint64_t fixed = 0x600000000000ull + (uint64_t)memory_type * P2_DIRECT_MEMORY_SIZE;
    void *got = mmap((void *)(uintptr_t)fixed, (size_t)P2_DIRECT_MEMORY_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == MAP_FAILED) {
        got = mmap(NULL, (size_t)P2_DIRECT_MEMORY_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (got != MAP_FAILED)
            fprintf(stderr,
                    "[hle] direct memory type %llu: fixed reservation at 0x%llx unavailable; placed "
                    "by the kernel at %p (guest words are then run-local)\n",
                    (unsigned long long)memory_type, (unsigned long long)fixed, got);
    }
    if (got == MAP_FAILED) {
        if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
            fprintf(stderr, "[hle] direct memory type %llu: cannot reserve %llu bytes: %s\n",
                    (unsigned long long)memory_type, (unsigned long long)P2_DIRECT_MEMORY_SIZE,
                    strerror(errno));
        return NULL;
    }
    pool->base = got;
    pool->next = 0;
    pool->mapped = 0;
    direct_region_add_ex((uint64_t)(uintptr_t)got, P2_DIRECT_MEMORY_SIZE, 1);
    return pool;
}

/* The host base and length of a direct-memory pool the guest allocated from, so a
 * GPU virtual address in an aperture can be resolved back to the bytes the guest
 * wrote there (src/runtime/modules/libgnmdriver.c). Returns 0 when the pool was
 * never created. */
/* The bookkeeping behind P2_GPU_MEMSCAN: total allocations, total mapped bytes and
 * each pool's high-water offset. Read-only; never allocates. */
void p2_direct_stats(unsigned long *allocs, unsigned long *maps,
                     unsigned long *block_failures, uint64_t *mapped_total,
                     uint64_t *used_total)
{
    uint64_t mapped = 0, used = 0;
    for (unsigned i = 0; i < P2_DIRECT_TYPES; i++) {
        mapped += g_direct_pool[i].mapped;
        used += g_direct_pool[i].next;
    }
    if (allocs)
        *allocs = g_direct_alloc_calls;
    if (maps)
        *maps = g_direct_map_calls;
    if (block_failures)
        *block_failures = g_direct_block_failures;
    if (mapped_total)
        *mapped_total = mapped;
    if (used_total)
        *used_total = used;
}

int p2_direct_pool_host(unsigned pool_index, uint64_t *base, uint64_t *len)
{
    if (pool_index >= P2_DIRECT_TYPES || !g_direct_pool[pool_index].base)
        return 0;
    if (base)
        *base = (uint64_t)(uintptr_t)g_direct_pool[pool_index].base;
    if (len)
        *len = g_direct_pool[pool_index].mapped;
    return 1;
}

/* Resolves a GPU virtual address to the guest bytes behind it.
 *
 * The address the guest submits is 32 bits wide, and the engine builds it as a
 * truncation of the *CPU* address it was given: measured on this guest, the type-0
 * pool is mapped at host 0x7efbd8000000 (low 32 bits 0xd8000000) and the DCB it
 * submits is GPU 0xdfdffe98, exactly 0xd8000000 + 0x7dffe98 with the offset inside
 * the 0x8000000-byte pool that sceKernelMapDirectMemory recorded for it. So the
 * translation is: a GPU address belongs to the pool whose low 32 bits, subtracted
 * from it, land inside that pool's mapped extent. Nothing is assumed about a fixed
 * aperture base. */
/* The region the guest mapped and the 32-bit word it forms from that pointer. A GPU address is a
 * truncation of the host pointer (sceKernelMapDirectMemory returns it, the engine's descriptors carry
 * it), and with several pools reserved the truncation can land inside more than one of them - the same
 * guest word then reads different pool bytes from run to run, because where each pool is reserved
 * differs. Recording the word the guest itself receives at map time removes that ambiguity: a lookup
 * that matches a registered region resolves to that region, never to whichever pool happens to have
 * compatible low bits. */
enum { P2_DIRECT_REGIONS = 256 };
typedef struct {
    uint32_t gpu32; /* the 32-bit word the guest forms from this address */
    uint64_t host;
    uint64_t len;
    int used;
    int kind; /* 0 = a region the guest mapped, 1 = the pool reservation itself */
} p2_direct_region;
static p2_direct_region g_direct_regions[P2_DIRECT_REGIONS];
static pthread_mutex_t g_direct_region_lock = PTHREAD_MUTEX_INITIALIZER;

static void direct_region_add_ex(uint64_t host, uint64_t len, int kind)
{
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS; i++) {
        if (g_direct_regions[i].used)
            continue;
        g_direct_regions[i] =
            (p2_direct_region){(uint32_t)(host & 0xFFFFFFFFull), host, len, 1, kind};
        break;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
}

static void direct_region_add(uint64_t host, uint64_t len)
{
    direct_region_add_ex(host, len, 0);
}

/* Resolves through the registered regions first: an exact answer when the word belongs to one, and
 * NULL when it belongs to none (the caller then falls back to the pool heuristic). */
/* How much of a pool reservation the guest actually mapped, i.e. how much of it is guest memory.
 * The reservation is 2 GiB of anonymous address space; the engine maps windows of it
 * (`sceKernelMapDirectMemory`) and only those windows are bytes the guest can name. A guest word
 * whose offset inside the reservation is beyond every mapped window is *unallocated reservation*:
 * nothing the guest allocated lives there. Returns 0 when the host base is not a pool. */
static uint64_t direct_pool_mapped_at(uint64_t host)
{
    uint64_t span = 0;
    for (unsigned i = 0; i < P2_DIRECT_TYPES; i++) {
        if (g_direct_pool[i].base && (uint64_t)(uintptr_t)g_direct_pool[i].base == host) {
            span = g_direct_pool[i].mapped;
            break;
        }
    }
    return span;
}

/* The most specific registered region that contains the *word*. A footprint may be larger than the
 * region that owns its first byte (the guest maps small windows of a large pool), so the word decides
 * the owner and the caller is told how much of its range lies inside. */
static int direct_region_owner(uint64_t gpu_addr, int *region_index, uint64_t *region_host,
                               uint64_t *region_len, uint64_t *region_off, int *region_kind)
{
    int best_i = -1;
    uint64_t best_off = 0;
    uint64_t best_len = 0;
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS; i++) {
        const p2_direct_region *r = &g_direct_regions[i];
        if (!r->used)
            continue;
        uint64_t off = (gpu_addr - (uint64_t)r->gpu32) & 0xFFFFFFFFull;
        if (off >= r->len)
            continue;
        /* Prefer the mapped allocation (kind 0) over the pool, and the smallest range among
         * equals: the more specific claim wins, deterministically. */
        int better = best_i < 0;
        if (!better) {
            int best_kind = g_direct_regions[best_i].kind;
            if (r->kind < best_kind)
                better = 1;
            else if (r->kind == best_kind && r->len < best_len)
                better = 1;
        }
        if (better) {
            best_i = (int)i;
            best_off = off;
            best_len = r->len;
        }
    }
    if (best_i >= 0) {
        if (region_index) *region_index = best_i;
        if (region_host) *region_host = g_direct_regions[best_i].host;
        if (region_len) *region_len = g_direct_regions[best_i].len;
        if (region_off) *region_off = best_off;
        if (region_kind) *region_kind = g_direct_regions[best_i].kind;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
    return best_i;
}

static void *direct_region_resolve(uint64_t gpu_addr, uint64_t len, int *region_index,
                                   uint64_t *region_host, uint64_t *region_len, uint64_t *region_off)
{
    void *best = NULL;
    uint64_t best_off = 0;
    int best_i = -1;
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS; i++) {
        const p2_direct_region *r = &g_direct_regions[i];
        if (!r->used)
            continue;
        uint64_t off = (gpu_addr - (uint64_t)r->gpu32) & 0xFFFFFFFFull;
        if (off >= r->len || len > r->len - off)
            continue;
        /* A pool reservation is address space, not guest memory: only the extent the guest mapped
         * out of it can be read. Without this the reservation's 2 GiB of untouched tail answered for
         * every 32-bit word below its size and shadowed the real allocation (measured: the sampled
         * texture's word 0x08ddbf80 resolved to 0x600008ddbf80, an unmapped offset 0x8ddbf80 into a
         * type-0 pool whose guest-mapped extent is 0x8000000, while the bytes the sampler reads live
         * in a guest heap block that the same word names). */
        if (r->kind == 1) {
            uint64_t span = direct_pool_mapped_at(r->host);
            if (!span || off >= span || len > span - off)
                continue;
        }
        if (!best || off < best_off) {
            best = (void *)(uintptr_t)(r->host + off);
            best_off = off;
            best_i = (int)i;
        }
    }
    if (best) {
        if (region_index) *region_index = best_i;
        if (region_host) *region_host = g_direct_regions[best_i].host;
        if (region_len) *region_len = g_direct_regions[best_i].len;
        if (region_off) *region_off = best_off;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
    return best;
}

/* Describes where a guest word resolves, for the write watch: which registered region owns it, that
 * region's host base and size, and the offset inside it. */
unsigned p2_direct_region_count(void)
{
    unsigned n = 0;
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS; i++)
        n += g_direct_regions[i].used ? 1u : 0u;
    pthread_mutex_unlock(&g_direct_region_lock);
    return n;
}

int p2_direct_describe(uint32_t gpu32, uint64_t len, char *buf, size_t cap)
{
    int idx = -1, kind = -1;
    uint64_t host = 0, rlen = 0, off = 0;
    if (direct_region_owner(gpu32, &idx, &host, &rlen, &off, &kind) >= 0) {
        uint64_t fit = (off < rlen && len <= rlen - off) ? len : (rlen - off);
        int n = snprintf(buf, cap,
                         "%s %d: host 0x%llx end 0x%llx len 0x%llx, offset 0x%llx, %s (%llu of "
                         "%llu byte(s) inside)",
                         kind == 0 ? "allocation" : "pool", idx, (unsigned long long)host,
                         (unsigned long long)(host + rlen), (unsigned long long)rlen,
                         (unsigned long long)off,
                         (off < rlen && len <= rlen - off) ? "inside"
                                                           : "starts inside, range exceeds it",
                         (unsigned long long)fit, (unsigned long long)len);
        /* A pool reservation is address space; the guest maps windows of it. Say how much of the
         * reservation is guest memory, and whether this offset is inside that or in the untouched
         * tail, because the two are different answers to "which allocation holds these bytes". */
        if (kind == 1 && n > 0 && (size_t)n < cap) {
            uint64_t span = direct_pool_mapped_at(host);
            n += snprintf(buf + n, cap - (size_t)n,
                          "; guest-mapped extent 0x%llx: %s", (unsigned long long)span,
                          (span && off < span) ? "offset is guest memory"
                                               : "offset is beyond it (unallocated reservation)");
        }
        return n;
    }
    return snprintf(buf, cap, "no registered region contains the word");
}

/* Which registered region holds a *host* range. A descriptor base can reach a guest-mapped
 * allocation through more than one word form (the word as a byte address, or the 256-byte-unit
 * base shifted and with the mapping tag restored), and the region that holds the resolved pointer
 * is the answer to "which allocation are these bytes": it is a question about the process's own
 * mapping list, not about the 32-bit word, so it is asked in host space. */
int p2_direct_describe_host(uintptr_t host, uint64_t len, char *buf, size_t cap)
{
    int best_i = -1, best_kind = 0;
    uint64_t best_len = 0, best_off = 0;
    uint32_t best_word = 0;
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS; i++) {
        const p2_direct_region *r = &g_direct_regions[i];
        if (!r->used)
            continue;
        if (host < r->host || len > r->len || host - r->host > r->len - len)
            continue;
        int better = best_i < 0 || r->kind < best_kind || (r->kind == best_kind && r->len < best_len);
        if (better) {
            best_i = (int)i;
            best_kind = r->kind;
            best_len = r->len;
            best_off = host - r->host;
            best_word = r->gpu32;
        }
    }
    int kind = best_kind;
    uint64_t host_base = 0, rlen = 0;
    const uint64_t off = best_off;
    uint32_t word = best_word;
    if (best_i >= 0) {
        host_base = g_direct_regions[best_i].host;
        rlen = g_direct_regions[best_i].len;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
    if (best_i < 0)
        return snprintf(buf, cap, "no registered region holds host 0x%llx",
                        (unsigned long long)host);
    return snprintf(buf, cap,
                    "registry region %d (%s, guest word %08x): host 0x%llx end 0x%llx len 0x%llx, "
                    "host offset 0x%llx, inside (%llu of %llu byte(s) inside)",
                    best_i, kind == 0 ? "mapped allocation" : "pool reservation", word,
                    (unsigned long long)host_base, (unsigned long long)(host_base + rlen),
                    (unsigned long long)rlen, (unsigned long long)off,
                    (unsigned long long)(len < rlen - off ? len : rlen - off),
                    (unsigned long long)len);
}

/* One pool's placement and guest-mapped extent, for the write watch's provider table: host base,
 * reserve size, mapped extent, and whether the base is the fixed placement this build asked for
 * (0x600000000000 + type * 2 GiB) or a kernel-chosen fallback (guest words then run-local). */
int p2_direct_pool_info(unsigned i, uint64_t *host, uint64_t *reserve, uint64_t *mapped,
                        int *fixed)
{
    if (i >= P2_DIRECT_TYPES || !g_direct_pool[i].base)
        return 0;
    uint64_t base = (uint64_t)(uintptr_t)g_direct_pool[i].base;
    if (host)
        *host = base;
    if (reserve)
        *reserve = P2_DIRECT_MEMORY_SIZE;
    if (mapped)
        *mapped = g_direct_pool[i].mapped;
    if (fixed)
        *fixed = base == 0x600000000000ull + (uint64_t)i * P2_DIRECT_MEMORY_SIZE;
    return 1;
}


/* Every registered region whose range contains the word: the 32-bit truncation is ambiguous when two
 * pools are a power-of-two apart, so the caller is given all candidates and says so instead of picking
 * one silently. Returns the number written to the arrays (up to cap). */
int p2_direct_candidates(uint32_t gpu32, uint64_t len, uint64_t *hosts, int *kinds, int *ids, int cap)
{
    int n = 0;
    pthread_mutex_lock(&g_direct_region_lock);
    for (unsigned i = 0; i < P2_DIRECT_REGIONS && n < cap; i++) {
        const p2_direct_region *r = &g_direct_regions[i];
        if (!r->used)
            continue;
        uint64_t off = ((uint64_t)gpu32 - (uint64_t)r->gpu32) & 0xFFFFFFFFull;
        if (off >= r->len)
            continue;
        hosts[n] = r->host + off;
        kinds[n] = r->kind;
        ids[n] = (int)i;
        n++;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
    (void)len;
    return n;
}

/* The registry, for the walk: every entry with the word it yields and the range it covers. */
int p2_direct_region_snapshot(unsigned i, uint32_t *gpu32, uint64_t *host, uint64_t *len, int *kind)
{
    int found = 0;
    pthread_mutex_lock(&g_direct_region_lock);
    if (i < P2_DIRECT_REGIONS && g_direct_regions[i].used) {
        if (gpu32) *gpu32 = g_direct_regions[i].gpu32;
        if (host) *host = g_direct_regions[i].host;
        if (len) *len = g_direct_regions[i].len;
        if (kind) *kind = g_direct_regions[i].kind;
        found = 1;
    }
    pthread_mutex_unlock(&g_direct_region_lock);
    return found;
}

void *p2_direct_resolve(uint64_t gpu_addr, uint64_t len)
{
    if (!len)
        return NULL;
    {
        int idx;
        void *exact = direct_region_resolve(gpu_addr, len, &idx, NULL, NULL, NULL);
        if (exact)
            return exact;
    }
    /* The engine passes two forms of the same address: the GPU form (low 32 bits,
     * e.g. 0xc3dffe98 for a command buffer) and, for shader code it allocated itself,
     * the full address the pool is mapped at (e.g. 0x7fe9c3dffe98, measured on
     * sceGnmSetPsShader). Both name the same pool bytes, so both resolve. */
    for (unsigned i = 0; i < P2_DIRECT_TYPES; i++) {
        p2_direct_pool *pool = &g_direct_pool[i];
        if (!pool->base || !pool->mapped)
            continue;
        uint64_t host = (uint64_t)(uintptr_t)pool->base;
        if (gpu_addr < host)
            continue;
        uint64_t off = gpu_addr - host;
        if (off >= pool->mapped || len > pool->mapped - off)
            continue;
        return (uint8_t *)pool->base + off;
    }
    if (gpu_addr > 0xFFFFFFFFull)
        return NULL;
    for (unsigned i = 0; i < P2_DIRECT_TYPES; i++) {
        p2_direct_pool *pool = &g_direct_pool[i];
        if (!pool->base || !pool->mapped)
            continue;
        /* The truncation is modular: measured (2026-12-06, P2_GNM_LOG run) a pool at host
         * 0x7f31fc000000 whose DCB sits 0x7dffe98 into it is submitted as GPU
         * 0x03dffe98 - 0xfc000000 + 0x07dffe98 overflows 32 bits and wraps. Subtracting
         * the low bits without the wrap made every buffer of such a run unresolvable. */
        uint64_t low = (uint64_t)(uintptr_t)pool->base & 0xFFFFFFFFull;
        uint64_t off = (gpu_addr - low) & 0xFFFFFFFFull;
        if (off >= pool->mapped || len > pool->mapped - off)
            continue;
        void *at = pool->base + off;
        /* The reservation is mapped private anonymous memory, so the pointer is
         * readable; the bounds above are what keep a stray address out. */
        return at;
    }
    return NULL;
}

static uint64_t h_get_direct_memory_size(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                         uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
        fprintf(stderr, "[hle] sceKernelGetDirectMemorySize() -> 0x%llx\n",
                (unsigned long long)P2_DIRECT_MEMORY_SIZE);
    return P2_DIRECT_MEMORY_SIZE;
}

static uint64_t h_allocate_direct_memory(uint64_t search_start, uint64_t search_end, uint64_t len,
                                         uint64_t alignment, uint64_t memory_type, uint64_t phys_out)
{
    p2_direct_pool *pool = direct_pool(memory_type);
    if (!pool)
        return P2_KERNEL_ERROR_ENOMEM;
    if (alignment < P2_DIRECT_ALIGN_MIN)
        alignment = P2_DIRECT_ALIGN_MIN;
    /* An allocation the caller only bounds with searchEnd (0 means unbounded) has
     * to fit both below that bound and inside the reservation. */
    uint64_t limit = P2_DIRECT_MEMORY_SIZE;
    if (search_end && search_end < limit)
        limit = search_end;

    pthread_mutex_lock(&g_direct_lock);
    uint64_t at = (pool->next + alignment - 1) & ~(alignment - 1);
    if (at < search_start)
        at = (search_start + alignment - 1) & ~(alignment - 1);
    if (len == 0 || at + len < at || at + len > limit) {
        pthread_mutex_unlock(&g_direct_lock);
        if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
            fprintf(stderr,
                    "[hle] sceKernelAllocateDirectMemory: 0x%llx bytes (type %llu) do not fit "
                    "below 0x%llx\n",
                    (unsigned long long)len, (unsigned long long)memory_type,
                    (unsigned long long)limit);
        return P2_KERNEL_ERROR_ENOMEM;
    }
    pool->next = at + len;
    g_direct_alloc_calls++;
    int recorded = 0;
    for (unsigned i = 0; i < P2_DIRECT_BLOCKS; i++) {
        if (g_direct_blocks[i].used)
            continue;
        g_direct_blocks[i] = (p2_direct_block){at, len, memory_type, 1};
        recorded = 1;
        break;
    }
    if (!recorded)
        g_direct_block_failures++;
    pthread_mutex_unlock(&g_direct_lock);

    if (!p2_hle_guest_writable(phys_out, sizeof(uint64_t)))
        return P2_KERNEL_ERROR_ENOMEM;
    *(uint64_t *)(uintptr_t)phys_out = at;
    if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
        fprintf(stderr,
                "[hle] sceKernelAllocateDirectMemory(0x%llx..0x%llx, 0x%llx, align 0x%llx, type "
                "%llu) -> offset 0x%llx\n",
                (unsigned long long)search_start, (unsigned long long)search_end,
                (unsigned long long)len, (unsigned long long)alignment,
                (unsigned long long)memory_type, (unsigned long long)at);
    return 0;
}

static uint64_t h_map_direct_memory(uint64_t addr_out, uint64_t len, uint64_t prot, uint64_t flags,
                                    uint64_t offset, uint64_t alignment)
{
    (void)prot; (void)flags; (void)alignment;
    __atomic_add_fetch(&g_direct_map_calls, 1, __ATOMIC_RELAXED);
    /* sceKernelMapDirectMemory has no memoryType argument: the pool is the one
     * the matching allocation took its offset from (recorded above). */
    p2_direct_pool *pool = NULL;
    for (unsigned i = 0; i < P2_DIRECT_BLOCKS; i++) {
        if (g_direct_blocks[i].used && g_direct_blocks[i].offset == offset &&
            len <= g_direct_blocks[i].length) {
            pool = &g_direct_pool[g_direct_blocks[i].type];
            break;
        }
    }
    if (!pool)
        pool = direct_pool(0);
    if (!pool)
        return P2_KERNEL_ERROR_ENOMEM;
    if (offset >= P2_DIRECT_MEMORY_SIZE || len == 0 || offset + len < offset ||
        offset + len > P2_DIRECT_MEMORY_SIZE)
        return P2_KERNEL_ERROR_ENOMEM;
    uint64_t host = (uint64_t)(uintptr_t)pool->base + offset;
    /* *addr is in/out: 0 or -1 asks for a fresh address, anything else is the
     * address the caller already reserved. The reservation is one mapping, so the
     * address we can honour is ours; report a mismatch instead of silently mapping
     * somewhere the guest will not look. */
    if (p2_hle_guest_pointer(addr_out, sizeof(uint64_t))) {
        uint64_t want = *(uint64_t *)(uintptr_t)addr_out;
        if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
            fprintf(stderr,
                    "[hle] sceKernelMapDirectMemory: guest asked for 0x%llx, offset 0x%llx, "
                    "0x%llx byte(s)\n",
                    (unsigned long long)want, (unsigned long long)offset, (unsigned long long)len);
        if (want != 0 && want != ~0ull && want != host &&
            !p2_hle_guest_writable(want, len)) {
            if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
                fprintf(stderr,
                        "[hle] sceKernelMapDirectMemory: asked for 0x%llx, the reservation gives "
                        "0x%llx\n",
                        (unsigned long long)want, (unsigned long long)host);
        }
    }
    if (!p2_hle_guest_writable(addr_out, sizeof(uint64_t)))
        return P2_KERNEL_ERROR_ENOMEM;
    *(uint64_t *)(uintptr_t)addr_out = host;
    direct_region_add(host, len);
    if (offset + len > pool->mapped)
        pool->mapped = offset + len;
    if (g_direct_reports++ < P2_DIRECT_REPORT_CAP)
        fprintf(stderr, "[hle] sceKernelMapDirectMemory(offset 0x%llx, 0x%llx bytes) -> 0x%llx\n",
                (unsigned long long)offset, (unsigned long long)len, (unsigned long long)host);
    return 0;
}


/* sceKernelVirtualQuery(const void *addr, int32_t flags, OrbisVirtualQueryInfo *info,
 *                       size_t infoSize) -> 0 or an error.
 *
 * The engine's own memory manager calls this once per run (guest 0x8e5a98, with the pointer
 * to describe taken from its own object at +0x20, flags 0 and infoSize 0x48) and then
 * refuses the pointer unless the answer says two things: bit 1 of the flag byte at +0x20
 * (`is_direct`, checked at 0x408e5aa1) and memory type 0 at +0x1c (0x408e5aa7). Before this
 * export existed the call was not registered at all, so it answered 0 with the 72-byte stack
 * struct untouched and the guest validated whatever bytes happened to be there.
 *
 * Layout and field meaning are shadPS4's OrbisVirtualQueryInfo (memory.h:55, 72 bytes with a
 * static_assert, GPL-2.0; docs/REFERENCES.md) and the answering rules follow its
 * MemoryManager::VirtualQuery (memory/kernel.cpp:436): the entry that contains the address,
 * zeroed, with `start`/`end` clamped to the allocation, `name`, protection, memory type, and
 * the flag bits. What is local is the region model behind it, because this port has no virtual
 * memory map: it has direct-memory pools (one reservation per memory type, `g_direct_pool`),
 * the loaded image inside the guest arena, and a host heap for everything else. So:
 *
 *  - an address inside a direct-memory pool answers `is_direct` and `is_committed`, with the
 *    pool's own memory type and, when the guest allocated a block that contains the address,
 *    that block's bounds (that is the `sceKernelAllocateDirectMemory` record);
 *  - any other mapped guest memory answers `is_flexible` and `is_committed`, with type 0, over
 *    the one 4 KiB page that holds the address, because a page is exactly what this runtime
 *    knows is committed (module.c's own `page_is_mapped` test);
 *  - an unmapped address answers EACCES, as the reference does.
 * `flags` bit 0 ("report the next entry when the address is not mapped") is not modelled: the
 * runtime has no ordered map to step through, and the guest passes 0.
 */
#define P2_VQ_SIZE 0x48u
#define P2_VQ_OFF_START 0x00u
#define P2_VQ_OFF_END 0x08u
#define P2_VQ_OFF_OFFSET 0x10u
#define P2_VQ_OFF_PROT 0x18u
#define P2_VQ_OFF_MTYPE 0x1cu
#define P2_VQ_OFF_FLAGS 0x20u
#define P2_VQ_OFF_NAME 0x28u
/* The flag byte's bits, in the reference's declaration order (memory.h:61). */
#define P2_VQ_FLEXIBLE 0x01u
#define P2_VQ_DIRECT 0x02u
#define P2_VQ_STACK 0x04u
#define P2_VQ_POOLED 0x08u
#define P2_VQ_COMMITTED 0x10u
/* ORBIS_KERNEL_PROT_CPU_READ|CPU_WRITE|GPU_READ|GPU_WRITE: every region this runtime maps is
 * readable and writable from both sides. */
#define P2_VQ_PROT_RW 0x0fu

static void vq_put(uint8_t *out, unsigned off, uint64_t value, unsigned width)
{
    memcpy(out + off, &value, width);
}

uint64_t p2_kernel_describe_region(uint64_t addr, uint8_t *out)
{
    memset(out, 0, P2_VQ_SIZE);
    if (!addr)
        return P2_KERNEL_ERROR_EACCES;
    /* Direct memory first: it is the only region whose type the guest can depend on, and the
     * engine's check asks for exactly that (is_direct + type 0). */
    pthread_mutex_lock(&g_direct_lock);
    for (unsigned t = 0; t < P2_DIRECT_TYPES; t++) {
        p2_direct_pool *pool = &g_direct_pool[t];
        uint64_t base = (uint64_t)(uintptr_t)pool->base;
        if (!base || !pool->mapped)
            continue;
        if (addr < base || addr >= base + pool->mapped)
            continue;
        uint64_t start = base;
        uint64_t end = base + pool->mapped;
        for (unsigned i = 0; i < P2_DIRECT_BLOCKS; i++) {
            if (!g_direct_blocks[i].used || g_direct_blocks[i].type != t)
                continue;
            uint64_t bs = base + g_direct_blocks[i].offset;
            uint64_t be = bs + g_direct_blocks[i].length;
            if (addr < bs || addr >= be)
                continue;
            start = bs;
            end = be;
            break;
        }
        pthread_mutex_unlock(&g_direct_lock);
        vq_put(out, P2_VQ_OFF_START, start, 8);
        vq_put(out, P2_VQ_OFF_END, end, 8);
        /* `offset` is the physical (direct-memory) address of `start`; this port's direct
         * memory *is* the reservation, so the two coincide, as they do in the reference. */
        vq_put(out, P2_VQ_OFF_OFFSET, start, 8);
        vq_put(out, P2_VQ_OFF_PROT, P2_VQ_PROT_RW, 4);
        vq_put(out, P2_VQ_OFF_MTYPE, t, 4);
        vq_put(out, P2_VQ_OFF_FLAGS, P2_VQ_DIRECT | P2_VQ_COMMITTED, 1);
        return 0;
    }
    pthread_mutex_unlock(&g_direct_lock);
    if (!p2_hle_guest_pointer(addr, 1))
        return P2_KERNEL_ERROR_EACCES;
    /* Mapped guest memory that is not a direct-memory pool: the image, the guest heap, a
     * thread stack. The runtime commits it page by page through the host, so the extent it
     * can honestly describe is the page that holds the address. */
    const uint64_t page = addr & ~(uint64_t)0xfffu;
    vq_put(out, P2_VQ_OFF_START, page, 8);
    vq_put(out, P2_VQ_OFF_END, page + 0x1000ull, 8);
    vq_put(out, P2_VQ_OFF_PROT, P2_VQ_PROT_RW, 4);
    vq_put(out, P2_VQ_OFF_MTYPE, 0, 4); /* ORBIS_KERNEL_WB_ONION, the reference's default */
    vq_put(out, P2_VQ_OFF_FLAGS, P2_VQ_FLEXIBLE | P2_VQ_COMMITTED, 1);
    return 0;
}

static uint64_t h_virtual_query(uint64_t addr, uint64_t flags, uint64_t info, uint64_t info_size,
                                uint64_t a5, uint64_t a6)
{
    (void)a5; (void)a6;
    if (!info || info_size < (uint64_t)P2_VQ_SIZE || !p2_hle_guest_writable(info, P2_VQ_SIZE))
        return P2_KERNEL_ERROR_EINVAL;
    uint64_t rc = p2_kernel_describe_region(addr, (uint8_t *)(uintptr_t)info);
    if (g_direct_reports++ < P2_DIRECT_REPORT_CAP) {
        uint64_t start = 0, end = 0;
        unsigned mtype = 0, vflags = 0;
        memcpy(&start, (const void *)(uintptr_t)(info + P2_VQ_OFF_START), 8);
        memcpy(&end, (const void *)(uintptr_t)(info + P2_VQ_OFF_END), 8);
        memcpy(&mtype, (const void *)(uintptr_t)(info + P2_VQ_OFF_MTYPE), 4);
        memcpy(&vflags, (const void *)(uintptr_t)(info + P2_VQ_OFF_FLAGS), 1);
        fprintf(stderr,
                "[hle] sceKernelVirtualQuery(0x%llx, flags 0x%llx) -> 0x%llx "
                "(start 0x%llx end 0x%llx type %u flags 0x%x)\n",
                (unsigned long long)addr, (unsigned long long)flags, (unsigned long long)rc,
                (unsigned long long)start, (unsigned long long)end, mtype, vflags);
    }
    return rc;
}

/* ---- condition variables ------------------------------------------------- */
/*
 * The engine's AK::IOThread waits on a condition variable
 * (`scePthreadCondWait`, guest 0x69f5e6 from the thread body). Leaving it
 * unimplemented returned 0 without waiting, and the guest then read 0xd4 through a
 * state object it expected the wait to have released (2026-12-05). Same object
 * convention as the mutexes above: the guest's object holds a pointer to ours.
 */
typedef struct {
    pthread_cond_t c;
} p2_cond;

static p2_cond *g_live_conds[128];
static size_t g_live_cond_count;
static pthread_mutex_t g_cond_table_lock = PTHREAD_MUTEX_INITIALIZER;

static int cond_live(const p2_cond *c)
{
    for (size_t i = 0; i < g_live_cond_count; i++)
        if (g_live_conds[i] == c)
            return 1;
    return 0;
}

static p2_cond *cond_of(uint64_t guest_cond)
{
    if (!guest_cond || !guest_object(guest_cond, "scePthreadCond"))
        return NULL;
    p2_cond *c = *(p2_cond **)(uintptr_t)guest_cond;
    if (!c || !cond_live(c))
        return NULL;
    return c;
}

/* scePthreadCondInit(ScePthreadCond *cond, const ScePthreadCondattr *attr) */
static uint64_t h_cond_init(uint64_t out, uint64_t attr, uint64_t c, uint64_t d, uint64_t e,
                            uint64_t f)
{
    (void)attr; (void)c; (void)d; (void)e; (void)f;
    if (!out || !guest_object(out, "scePthreadCondInit"))
        return EINVAL;
    p2_cond *v = calloc(1, sizeof(*v));
    if (!v)
        return ENOMEM;
    if (pthread_cond_init(&v->c, NULL) != 0) {
        free(v);
        return EINVAL;
    }
    pthread_mutex_lock(&g_cond_table_lock);
    if (g_live_cond_count < sizeof(g_live_conds) / sizeof(g_live_conds[0]))
        g_live_conds[g_live_cond_count++] = v;
    pthread_mutex_unlock(&g_cond_table_lock);
    *(p2_cond **)(uintptr_t)out = v;
    return 0;
}

static uint64_t h_cond_destroy(uint64_t guest_cond, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    if (!v)
        return 0;
    pthread_mutex_lock(&g_cond_table_lock);
    for (size_t i = 0; i < g_live_cond_count; i++) {
        if (g_live_conds[i] == v) {
            g_live_conds[i] = g_live_conds[--g_live_cond_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_cond_table_lock);
    pthread_cond_destroy(&v->c);
    free(v);
    *(void **)(uintptr_t)guest_cond = NULL;
    return 0;
}

/* P2_SYNC_TRACE=1: the first wait and the first signal per condition variable, with the guest
 * caller and whether the object exists in the runtime's table. A wait with no signal on the same
 * address is the shape of "thread parks forever", and a wait on an object that was never
 * initialised is the shape of "the guest used a static initialiser". */
static int sync_trace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_SYNC_TRACE");
        on = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return on;
}

static void sync_note_cond(const char *what, uint64_t addr, int found, uint64_t extra)
{
    static struct {
        uint64_t addr;
        unsigned waits, signals;
    } seen[24];
    static unsigned n;
    if (!sync_trace_on())
        return;
    unsigned k = 0;
    while (k < n && seen[k].addr != addr)
        k++;
    if (k == n) {
        if (n >= 24u)
            return;
        seen[n].addr = addr;
        seen[n].waits = seen[n].signals = 0;
        k = n++;
    }
    if (strncmp(what, "wait", 4) == 0) {
        if (seen[k].waits++ == 0u)
            fprintf(stderr,
                    "[sync] cond 0x%llx: first wait by host tid %ld (object %s), guest caller "
                    "0x%llx, extra 0x%llx\n",
                    (unsigned long long)addr, (long)syscall(SYS_gettid), found ? "known" : "unknown",
                    (unsigned long long)extra, (unsigned long long)0);
    } else if (seen[k].signals++ == 0u) {
        fprintf(stderr, "[sync] cond 0x%llx: first %s by host tid %ld from guest 0x%llx\n",
                (unsigned long long)addr, what, (long)syscall(SYS_gettid),
                (unsigned long long)extra);
    }
}

/* scePthreadCondWait(cond, mutex): releases the mutex while waiting, as pthread
 * condvars must. The guest passes the same object pair it built with
 * scePthreadMutexInit, so the host mutex behind it is the one to pass in. */
static uint64_t h_cond_wait(uint64_t guest_cond, uint64_t guest_mutex, uint64_t c, uint64_t d,
                            uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    p2_mutex *m = mutex_get_or_create(guest_mutex, "scePthreadCondWait");
    if (!v) {
        if (!cond_of(guest_cond))
            return EINVAL;
    }
    if (!m)
        return EINVAL;
    sync_note_cond("wait", guest_cond, v != NULL, p2_guest_active_caller());
    int rc = pthread_cond_wait(&v->c, &m->m);
    return rc == 0 ? 0 : (uint64_t)rc;
}

/* scePthreadCondTimedwait(cond, mutex, uint32_t microseconds) */
static uint64_t h_cond_timedwait(uint64_t guest_cond, uint64_t guest_mutex, uint64_t usec,
                                 uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    p2_mutex *m = mutex_get_or_create(guest_mutex, "scePthreadCondTimedwait");
    if (!v || !m)
        return EINVAL;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t nsec = (uint64_t)ts.tv_nsec + (usec % 1000000ull) * 1000ull;
    ts.tv_sec += (time_t)(usec / 1000000ull) + (time_t)(nsec / 1000000000ull);
    ts.tv_nsec = (long)(nsec % 1000000000ull);
    sync_note_cond("timedwait", guest_cond, v != NULL, p2_guest_active_caller());
    int rc = pthread_cond_timedwait(&v->c, &m->m, &ts);
    if (rc == ETIMEDOUT)
        return 0x8002003Bull; /* SCE_KERNEL_ERROR_ETIMEDOUT, the value the guest tests */
    return rc == 0 ? 0 : (uint64_t)rc;
}

static int ps4_errno(int host);

/* pthread_cond_timedwait(cond, mutex, const struct timespec *abstime): the POSIX
 * entry point, distinct from scePthreadCondTimedwait(cond, mutex, usec). The
 * guest builds an absolute CLOCK_REALTIME timespec (gettimeofday + 5 s in
 * DecompressionThreadProc, guest 0x40624bb9) and passes its address; sharing
 * the kernel handler treated that pointer as a relative microsecond count, so
 * a 5 s deadline became years. POSIX reports the error number directly. */
static uint64_t h_pthread_cond_timedwait(uint64_t guest_cond, uint64_t guest_mutex,
                                         uint64_t abstime, uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    p2_mutex *m = mutex_get_or_create(guest_mutex, "pthread_cond_timedwait");
    if (!v || !m)
        return (uint64_t)ps4_errno(EINVAL);
    struct timespec ts;
    if (!abstime || !p2_hle_guest_pointer(abstime, sizeof(ts)))
        return (uint64_t)ps4_errno(EFAULT);
    memcpy(&ts, (const void *)(uintptr_t)abstime, sizeof(ts));
    sync_note_cond("timedwait", guest_cond, v != NULL, p2_guest_active_caller());
    int rc = pthread_cond_timedwait(&v->c, &m->m, &ts);
    return rc == 0 ? 0 : (uint64_t)ps4_errno(rc);
}

static uint64_t h_cond_signal(uint64_t guest_cond, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    sync_note_cond("signal", guest_cond, v != NULL, p2_guest_active_caller());
    if (!v)
        return 0; /* signalling a condition nobody waits on is not an error here */
    return (uint64_t)pthread_cond_signal(&v->c);
}

static uint64_t h_cond_broadcast(uint64_t guest_cond, uint64_t b, uint64_t c, uint64_t d,
                                 uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_cond *v = cond_of(guest_cond);
    if (!v)
        return 0;
    return (uint64_t)pthread_cond_broadcast(&v->c);
}

/* sceSysmoduleLoadModule(id): this runtime is the module provider, so every module
 * the game loads is already inside the process and the call reports success. What it
 * loads is traced, and an export from a module nobody implemented still reports as
 * unimplemented when it is called. */
static unsigned g_sysmodule_reports;

static uint64_t h_sysmodule_load_module(uint64_t id, uint64_t b, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (g_sysmodule_reports < 20) {
        g_sysmodule_reports++;
        fprintf(stderr, "[hle] sceSysmoduleLoadModule(0x%llx)\n", (unsigned long long)id);
    }
    return 0;
}


/* ---- threads and semaphores ---------------------------------------------- */
/*
 * The engine starts worker threads (6 scePthreadCreate calls are observed before
 * the resource load). Until now nothing ran: the import answered 0 and the thread
 * never existed, which is exactly what a resource streamer that waits for its
 * worker would report as "unable to read". Each create now starts a real host
 * thread that enters the guest entry point with the guest's FS base set, so the
 * guest code executes normally.
 *
 * Gap, stated rather than hidden: every guest thread shares the main thread's TCB
 * (per-thread guest TLS is not implemented), and the attribute's requested stack
 * size is not honoured — the host stack is used.
 */
#define P2_MAX_THREADS 32

typedef struct {
    int used;
    pthread_t thread;
    uint64_t handle;
} p2_thread_record;

static p2_thread_record g_threads[P2_MAX_THREADS];
static pthread_mutex_t g_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_thread_reports;

typedef struct {
    uint64_t entry;
    uint64_t arg;
    uint64_t fs;
    uint64_t handle;
    /* The name the guest gave, and what the entry really runs: the engine launches every
     * worker through one trampoline (0x4b9a60) whose argument is a {fn, ctx} pair, so the
     * name alone does not say which body a thread runs. Recorded so the exit report can
     * name each thread and dump the context it was given (2026-12-07, ed). */
    char name[32];
    uint64_t fn;
    uint64_t ctx;
    /* The host tid, recorded by the thread itself: the exit report's other half ("all
     * threads now") lists waits by host tid, and before this the two halves could not be
     * joined, so which named thread sat in which wait was inferred from address proximity
     * (2026-12-07, ek). */
    int32_t host_tid;
} p2_thread_start;

/* One start record per thread slot: it outlives the thread's launch handshake, so
 * neither side frees it (see p2_thread_body). */
static p2_thread_start g_thread_starts[P2_MAX_THREADS];

/* A guest thread that has exited but not been joined keeps a valid pthread_t (so a
 * zero-signal pthread_kill says nothing) while its kernel task is gone. /proc is the only
 * place that distinction is visible. */
static int host_task_live(int32_t tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d", (int)tid);
    return access(path, F_OK) == 0;
}

static void *p2_thread_body(void *p)
{
    p2_thread_start start = *(p2_thread_start *)p;
    ((p2_thread_start *)p)->host_tid = (int32_t)syscall(SYS_gettid);
    /* The start record belongs to the creating thread's slot and lives as long as the
     * runtime: the creator still wrote `start->handle` after pthread_create returned,
     * so the child freeing it here was a use-after-free that corrupted glibc's tcache
     * (`free(): unaligned chunk detected in tcache 2`, 2026-12-05). */
    /* Each guest thread gets its own TCB: its own fs:0 self pointer, its own
     * canary at fs:0x28 and its own TLS slots, instead of sharing the main
     * thread's block (which let two workers clobber each other's canary and made
     * two runs disagree). The main thread's TCB is the fallback. */
    /* Record *this* thread's TLS base for the import path: an import served here must
     * restore this thread's glibc TLS, not whichever thread started the process. */
    p2_host_fs_capture();
    uint64_t host_fs = p2_host_fs_get();
    uint64_t tcb = p2_guest_tcb_alloc();
    p2_guest_fs_enter(tcb ? tcb : start.fs);
    void *(*entry)(void *) = (void *(*)(void *))(uintptr_t)start.entry;
    /* Gated: the ready handler's thread is the one that opens the start-up gate, so a
     * fault while it is still inside makes the ordering visible instead of inferred. */
    const char *dbg = getenv("P2_TRIE_DBG");
    int trace = dbg && *dbg && *dbg != '0' && start.entry >= 0x40642e00 &&
                start.entry < 0x40645000;
    /* stdio is host code: it must not run with the guest TCB in FS, or its first
     * TLS read lands at 0x308 and the run dies as "SIGSEGV address 0x308" (measured
     * 2026-12-05 on the armed run, where this trace was the only host call between
     * the FS switch and the guest entry). */
    if (trace) {
        p2_guest_fs_set(host_fs);
        fprintf(stderr, "[gate] ready thread entered (entry 0x%llx)\n",
                (unsigned long long)start.entry);
        p2_guest_fs_enter(tcb ? tcb : start.fs);
    }
    entry((void *)(uintptr_t)start.arg);
    /* P2_THREAD_TRACE=1: a guest thread whose body returned has ended. A load that stops
     * with its decompression or finish-load worker already gone is a pipeline that tore
     * itself down, which no stack dump of the survivors can show (2026-12-07, ee). */
    {
        const char *tt = getenv("P2_THREAD_TRACE");
        if (tt && *tt && *tt != '0') {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            p2_guest_fs_set(host_fs);
            fprintf(stderr, "[thread] %10.3f ms body returned: %s entry 0x%llx\n",
                    (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6,
                    start.name[0] ? start.name : "(unnamed)", (unsigned long long)start.entry);
            p2_guest_fs_enter(tcb ? tcb : start.fs);
        }
    }
    if (trace) {
        p2_guest_fs_set(host_fs);
        fprintf(stderr, "[gate] ready thread returned (entry 0x%llx)\n",
                (unsigned long long)start.entry);
        p2_guest_fs_set(tcb ? tcb : start.fs);
    }
    /* Back to the host's TLS before returning into glibc. The runtime restores
     * libc's FS base around every import, but this return is outside any import:
     * with FS still on the guest TCB, glibc's thread-exit cleanup read the
     * resolver state out of guest memory and `__res_iclose` faulted on
     * `0x10(%rbx)` with rbx = 0 (2026-12-05, thread 3, TID shown as 0x20808000). */
    p2_guest_fs_set(host_fs);
    return NULL;
}

/* ScePthreadAttr is a *pointer* to an attribute object, not an inline struct: the
 * guest's wrapper at 0x8d7b0c passes an 8-byte stack slot to
 * scePthreadAttrInit and passes that same slot to every setter. Writing a struct
 * in place (0x30 bytes, this port's first attempt) overran the slot and smashed
 * the caller's stack canary at [rbp-0x30] — measured with P2_WATCH: the slot went
 * 0xff96e9800001e0b8 -> 0x0 inside scePthreadAttrInit and the guest called
 * __stack_chk_fail at 0x8d7be1 right after the wrapper returned. The handle is a
 * pointer into this file's pool, so the guest's 8-byte slot is all it ever holds. */
#define P2_PTHREAD_ATTR_MAGIC 0x5032545441520002ull

typedef struct {
    uint64_t magic;
    uint64_t stack_size;
    uint64_t detach_state;
    uint64_t inherit_sched;
    uint64_t sched_policy;
    uint32_t sched_priority;
} p2_pthread_attr;

static p2_pthread_attr *pthread_attr_of(uint64_t handle)
{
    if (!handle || !p2_hle_guest_pointer(handle, sizeof(p2_pthread_attr)))
        return NULL;
    p2_pthread_attr *a = (p2_pthread_attr *)(uintptr_t)handle;
    return a->magic == P2_PTHREAD_ATTR_MAGIC ? a : NULL;
}

/* The attribute an 8-byte slot refers to, or NULL. */
static p2_pthread_attr *pthread_attr_slot(uint64_t slot)
{
    if (!slot || !p2_hle_guest_pointer(slot, sizeof(uint64_t)))
        return NULL;
    return pthread_attr_of(*(const uint64_t *)(uintptr_t)slot);
}

/* scePthreadAttrInit(ScePthreadAttr *attr) */
static uint64_t h_pthread_attr_init(uint64_t attr, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_writable(attr, sizeof(uint64_t)))
        return (uint64_t)-1;
    p2_pthread_attr *a = calloc(1, sizeof(*a));
    if (!a)
        return (uint64_t)-1;
    a->magic = P2_PTHREAD_ATTR_MAGIC;
    *(uint64_t *)(uintptr_t)attr = (uint64_t)(uintptr_t)a;
    return 0;
}

static uint64_t h_pthread_attr_destroy(uint64_t attr, uint64_t b, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_pthread_attr *a = pthread_attr_slot(attr);
    if (a) {
        a->magic = 0;
        free(a);
    }
    if (p2_hle_guest_writable(attr, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)attr = 0;
    return 0;
}

static uint64_t h_pthread_attr_setstacksize(uint64_t attr, uint64_t size, uint64_t c, uint64_t d,
                                            uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_pthread_attr *a = pthread_attr_slot(attr);
    if (!a)
        return (uint64_t)-1;
    a->stack_size = size;
    return 0;
}

/* The attribute setters that describe scheduling and detachment. This port runs
 * every guest thread on a host thread, so the values are recorded on the object
 * and honoured where they can be (stack size) and ignored where they cannot
 * (priority, policy). */
static uint64_t h_pthread_attr_setvalue(uint64_t attr, uint64_t value, uint64_t which, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_pthread_attr *a = pthread_attr_slot(attr);
    if (!a)
        return (uint64_t)-1;
    switch (which) {
    case 0: a->detach_state = value; break;
    case 1: a->inherit_sched = value; break;
    case 2: a->sched_policy = value; break;
    case 3: a->sched_priority = (uint32_t)value; break;
    default: break;
    }
    return 0;
}

static uint64_t h_attr_setdetachstate(uint64_t attr, uint64_t v, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)c;
    return h_pthread_attr_setvalue(attr, v, 0, d, e, f);
}

static uint64_t h_attr_setinheritsched(uint64_t attr, uint64_t v, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)c;
    return h_pthread_attr_setvalue(attr, v, 1, d, e, f);
}

static uint64_t h_attr_setschedpolicy(uint64_t attr, uint64_t v, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)c;
    const char *dbg = getenv("P2_TRIE_DBG");
    if (dbg && *dbg && *dbg != '0')
        fprintf(stderr, "[gate] attr setschedpolicy: policy %llu\n", (unsigned long long)v);
    return h_pthread_attr_setvalue(attr, v, 2, d, e, f);
}

/* scePthreadAttrSetschedparam(attr, const ScePthreadSchedParam *param) */
static uint64_t h_attr_setschedparam(uint64_t attr, uint64_t param, uint64_t c, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_pthread_attr *a = pthread_attr_slot(attr);
    if (!a)
        return (uint64_t)-1;
    if (param && p2_hle_guest_pointer(param, sizeof(uint32_t)))
        a->sched_priority = *(const uint32_t *)(uintptr_t)param;
    return 0;
}

/* scePthreadAttrGetschedparam(attr, ScePthreadSchedParam *param) */
static uint64_t h_attr_getschedparam(uint64_t attr, uint64_t param, uint64_t c, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_pthread_attr *a = pthread_attr_slot(attr);
    if (!a || !p2_hle_guest_writable(param, sizeof(uint32_t)))
        return (uint64_t)-1;
    *(uint32_t *)(uintptr_t)param = a->sched_priority ? a->sched_priority : 700;
    return 0;
}

/* scePthreadCreate(ScePthread *thread, const ScePthreadAttr *attr,
 *                  void *(*entry)(void *), void *arg, const char *name) */
static uint64_t h_pthread_create(uint64_t out, uint64_t attr, uint64_t entry, uint64_t arg,
                                 uint64_t name, uint64_t f)
{
    (void)f;
    if (!p2_hle_guest_writable(out, sizeof(uint64_t)))
        return (uint64_t)-1;
    if (!p2_hle_guest_pointer(entry, 1))
        return (uint64_t)-1;
    uint64_t stack_size = 0;
    p2_pthread_attr *aattr = pthread_attr_slot(attr);
    if (aattr)
        stack_size = aattr->stack_size;
    p2_thread_start *start = NULL;
    pthread_attr_t pa;
    pthread_attr_init(&pa);
    if (stack_size >= 0x10000 && stack_size <= 0x4000000)
        pthread_attr_setstacksize(&pa, (size_t)stack_size);
    pthread_mutex_lock(&g_thread_lock);
    unsigned slot = P2_MAX_THREADS;
    for (unsigned i = 0; i < P2_MAX_THREADS; i++) {
        if (!g_threads[i].used) {
            slot = i;
            break;
        }
    }
    if (slot == P2_MAX_THREADS) {
        pthread_mutex_unlock(&g_thread_lock);
        pthread_attr_destroy(&pa);
        return (uint64_t)-1;
    }
    start = &g_thread_starts[slot];
    start->entry = entry;
    start->arg = arg;
    start->fs = p2_guest_fs_get();
    /* A launcher trampoline takes {fn, ctx} as its argument; a direct entry takes its own
     * context. Both cases are recorded, so the exit report shows the real body. */
    start->fn = entry;
    start->ctx = arg;
    if (p2_hle_guest_pointer(arg, 16)) {
        uint64_t cand_fn = 0, cand_ctx = 0;
        memcpy(&cand_fn, (void *)(uintptr_t)arg, 8);
        memcpy(&cand_ctx, (void *)(uintptr_t)(arg + 8), 8);
        if (p2_hle_guest_pointer(cand_fn, 1)) {
            start->fn = cand_fn;
            start->ctx = cand_ctx;
        }
    }
    if (p2_hle_guest_pointer(name, 1)) {
        const char *nm = (const char *)(uintptr_t)name;
        size_t k = 0;
        for (; k + 1 < sizeof(start->name) && nm[k]; k++)
            start->name[k] = nm[k];
        start->name[k] = 0;
    } else {
        start->name[0] = 0;
    }
    pthread_t th;
    if (pthread_create(&th, &pa, p2_thread_body, start) != 0) {
        pthread_mutex_unlock(&g_thread_lock);
        pthread_attr_destroy(&pa);
        return (uint64_t)-1;
    }
    g_threads[slot].used = 1;
    g_threads[slot].thread = th;
    g_threads[slot].handle = (uint64_t)(uintptr_t)th;
    start->handle = g_threads[slot].handle;
    uint64_t handle = g_threads[slot].handle;
    pthread_mutex_unlock(&g_thread_lock);
    pthread_attr_destroy(&pa);
    *(uint64_t *)(uintptr_t)out = handle;
    if (g_thread_reports < 40) {
        g_thread_reports++;
        const char *n = NULL;
        if (p2_hle_guest_pointer(name, 1))
            n = (const char *)(uintptr_t)name;
        fprintf(stderr, "[hle] scePthreadCreate -> thread %llu for entry 0x%llx (%s), arg 0x%llx\n",
                (unsigned long long)handle, (unsigned long long)entry, n ? n : "unnamed",
                (unsigned long long)arg);
    }
    return 0;
}

static uint64_t h_pthread_join(uint64_t thread, uint64_t retval, uint64_t c, uint64_t d,
                               uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_thread_lock);
    p2_thread_record *slot = NULL;
    for (unsigned i = 0; i < P2_MAX_THREADS; i++) {
        if (g_threads[i].used && g_threads[i].handle == thread) {
            slot = &g_threads[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_thread_lock);
        return (uint64_t)-1;
    }
    pthread_t th = slot->thread;
    slot->used = 0;
    pthread_mutex_unlock(&g_thread_lock);
    void *result = NULL;
    int rc = pthread_join(th, &result);
    if (retval && p2_hle_guest_writable(retval, 8))
        *(uint64_t *)(uintptr_t)retval = (uint64_t)(uintptr_t)result;
    return (uint64_t)rc;
}

static uint64_t h_pthread_exit(uint64_t value, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_exit((void *)(uintptr_t)value);
    return 0;
}

/* Guest thread identity. The guest uses the value `scePthreadSelf` gives it as an
 * index into its own tables (guest 0x695640 does `mov (%rax),%r12` then
 * `lea (%rax,%rax,4),%rbx; shl $4` — an 80-byte stride), so returning the host
 * pthread_t was wrong twice over: it is a host address the guest then multiplied
 * into a non-canonical one (SIGSEGV at 0x69565b, si_addr 0 because the address is
 * non-canonical), and it changes with ASLR, so two runs disagreed. Ids are small,
 * stable and allocated on first use per host thread. */
#define P2_MAX_GUEST_THREADS 64
static struct {
    pthread_t host;
    uint64_t id;
    int used;
} g_thread_ids[P2_MAX_GUEST_THREADS];
static pthread_mutex_t g_thread_id_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_next_thread_id = 1;

static uint64_t guest_thread_id(void)
{
    pthread_t self = pthread_self();
    pthread_mutex_lock(&g_thread_id_lock);
    for (int i = 0; i < P2_MAX_GUEST_THREADS; i++) {
        if (g_thread_ids[i].used && pthread_equal(g_thread_ids[i].host, self)) {
            uint64_t id = g_thread_ids[i].id;
            pthread_mutex_unlock(&g_thread_id_lock);
            return id;
        }
    }
    for (int i = 0; i < P2_MAX_GUEST_THREADS; i++) {
        if (!g_thread_ids[i].used) {
            g_thread_ids[i].used = 1;
            g_thread_ids[i].host = self;
            g_thread_ids[i].id = g_next_thread_id++;
            uint64_t id = g_thread_ids[i].id;
            pthread_mutex_unlock(&g_thread_id_lock);
            return id;
        }
    }
    pthread_mutex_unlock(&g_thread_id_lock);
    return 0;
}

static uint64_t h_pthread_self(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return guest_thread_id();
}

static uint64_t h_pthread_yield(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    sched_yield();
    return 0;
}

/* The scheduler-parameter pair: the guest stores into a ScePthreadSchedParam it
 * owns. Priorities are not modelled, so the object is written as "default" and the
 * call succeeds; any guest that reads it back gets what it wrote. */
/* Thread-level scheduler parameter setters: the value is accepted and stored nowhere
 * that a guest can read back; priorities are not modelled on host threads. */
static uint64_t h_pthread_schedparam(uint64_t thread, uint64_t param, uint64_t c, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)thread; (void)c; (void)d; (void)e; (void)f;
    if (param && p2_hle_guest_writable(param, 8))
        *(uint32_t *)(uintptr_t)param = 700; /* SCE_KERNEL_PRIO_DEFAULT */
    return 0;
}

/* Semaphores: a guest sem_t maps to a host sem_t kept in this table. */
#define P2_MAX_SEM 32
static struct {
    sem_t sem;
    int used;
    /* Hand-off accounting, so a worker blocked on an object nothing releases is a
     * reading of the run rather than an inference: waits counts the guest's calls,
     * posts the releases the runtime supplied, guest the object address. */
    unsigned long waits, posts;
    uint64_t guest;
} g_sems[P2_MAX_SEM];
static pthread_mutex_t g_sem_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t h_sem_init(uint64_t sem, uint64_t pshared, uint64_t value, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)pshared; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_writable(sem, sizeof(uint64_t)))
        return 2;
    pthread_mutex_lock(&g_sem_lock);
    for (unsigned i = 0; i < P2_MAX_SEM; i++) {
        if (g_sems[i].used)
            continue;
        if (sem_init(&g_sems[i].sem, 0, (unsigned)value) != 0) {
            pthread_mutex_unlock(&g_sem_lock);
            return 2;
        }
        g_sems[i].used = 1;
        *(uint64_t *)(uintptr_t)sem = (uint64_t)i + 1;
        pthread_mutex_unlock(&g_sem_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_sem_lock);
    return 2;
}

static uint64_t sem_of(uint64_t handle)
{
    if (handle == 0 || handle > P2_MAX_SEM || !g_sems[handle - 1].used)
        return 0;
    return handle;
}

/* The guest passes the *address* of its `sem_t` to every POSIX semaphore call
 * (`sem_wait(0x40d26050)` from guest 0x907e29); sem_init stored this runtime's
 * slot index in that object. Reading the argument as the index itself made every
 * wait after a successful init answer EINVAL 22 (2026-12-05), which is what sent
 * the Bink async thread into its error path. */
static uint64_t sem_slot(uint64_t object)
{
    if (!p2_hle_guest_writable(object, sizeof(uint64_t)))
        return 0;
    return sem_of(*(const uint64_t *)(uintptr_t)object);
}

/* The guest's errno. libkernel exports `__error()` (NID 0xF41703CA43E6A352),
 * which takes no arguments and returns the address of the calling thread's errno:
 * guest 0x907e34 calls it after a failed `sem_wait` and reads `(%rax)` against 4
 * (EINTR, retry) and 0x3c (ETIMEDOUT). Answering 0 made the guest read address 0
 * (2026-12-05). One word per guest thread id, like the id table itself. */
#define P2_MAX_ERRNO 64
static int g_errno_words[P2_MAX_ERRNO];

static int *guest_errno(void)
{
    uint64_t id = guest_thread_id();
    if (id >= P2_MAX_ERRNO)
        id = 0;
    return &g_errno_words[id];
}

/* The host's errno numbers are Linux's, the guest's are the PS4's (FreeBSD's
 * numbering), and the guest compares them literally: its Bink async thread retries
 * on 4 (EINTR) and treats 0x3c (ETIMEDOUT) as "the wait timed out", and anything
 * else trips its ud2 assert (guest 0x907e39, 2026-12-05). Linux's ETIMEDOUT is 110,
 * so a host value must never be stored in the guest's errno word. */
static int ps4_errno(int host)
{
    switch (host) {
    case EAGAIN: return 35;      /* host 11  -> PS4 EAGAIN */
    case EDEADLK: return 11;     /* host 35  -> PS4 EDEADLK */
    case ETIMEDOUT: return 60;   /* host 110 -> PS4 ETIMEDOUT (0x3c) */
    case ELOOP: return 62;       /* host 40  -> PS4 ELOOP */
    case ENAMETOOLONG: return 63;/* host 36  -> PS4 ENAMETOOLONG */
    case ENOTEMPTY: return 66;   /* host 39  -> PS4 ENOTEMPTY */
    case EOVERFLOW: return 84;   /* host 75  -> PS4 EOVERFLOW */
    case ECANCELED: return 85;   /* host 125 -> PS4 ECANCELED */
    default: return host;
    }
}

/* The guest's `sem_t` is opaque: the runtime keeps the host semaphore and stores
 * its slot in the guest object (sem_init above). A miss here is reported once per
 * distinct object, because the guest's own assert (ud2) only says "the errno was
 * not what I expected". */
static unsigned g_sem_miss_reports;

static void sem_report_miss(const char *what, uint64_t object)
{
    if (g_sem_miss_reports >= 8)
        return;
    g_sem_miss_reports++;
    uint64_t stored = 0;
    int writable = p2_hle_guest_writable(object, sizeof(uint64_t));
    if (writable)
        stored = *(const uint64_t *)(uintptr_t)object;
    fprintf(stderr,
            "[hle] %s: guest sem_t at 0x%llx (guest pointer %d, writable %d) holds slot %llu, "
            "not a live one\n",
            what, (unsigned long long)object, p2_hle_guest_pointer(object, sizeof(uint64_t)),
            writable, (unsigned long long)stored);
}

static uint64_t h_sem_wait(uint64_t sem, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    uint64_t h = sem_slot(sem);
    if (!h) {
        sem_report_miss("sem_wait", sem);
        *guest_errno() = EINVAL;
        return (uint64_t)-1;
    }
    g_sems[h - 1].waits++;
    g_sems[h - 1].guest = sem;
    /* Who waits, and from where: the run's thread table names the thread for a host tid, so a
     * semaphore nobody ever posts is attributed to the subsystem that is blocked on it instead
     * of being a bare count. Printed for the first wait of each object only. */
    if (g_sems[h - 1].waits == 1ul) {
        fprintf(stderr, "[sync] sem slot %llu (guest 0x%llx): first wait by host tid %ld, guest "
                        "caller 0x%llx\n",
                (unsigned long long)h, (unsigned long long)sem, (long)syscall(SYS_gettid),
                (unsigned long long)p2_guest_active_caller());
        /* P2_SEM_BT=1: the guest frame chain of the first wait on each semaphore. The immediate
         * caller is the guest's own sem_wait in its libc (0x907e29), which names nothing; the
         * frames above it are the engine's worker body, which is what has to be read. */
        static int want_bt = -1;
        if (want_bt < 0) {
            const char *e = getenv("P2_SEM_BT");
            want_bt = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (want_bt) {
            uint64_t rbp = p2_guest_last_rbp();
            for (unsigned i = 0; i < 10 && rbp; i++) {
                if (!p2_hle_guest_pointer(rbp, 16))
                    break;
                const uint64_t next = *(const uint64_t *)(uintptr_t)rbp;
                const uint64_t ret = *(const uint64_t *)(uintptr_t)(rbp + 8);
                fprintf(stderr, "[sync]   sem frame %u rbp 0x%llx return 0x%llx\n", i,
                        (unsigned long long)rbp, (unsigned long long)ret);
                if (next <= rbp)
                    break;
                rbp = next;
            }
        }
    }
    while (sem_wait(&g_sems[h - 1].sem) != 0) {
        if (errno != EINTR) {
            sem_report_miss("sem_wait", sem);
            *guest_errno() = ps4_errno(errno);
            return (uint64_t)-1;
        }
    }
    return 0;
}

/* sem_timedwait(sem_t *sem, const struct timespec *abs_timeout): an absolute
 * CLOCK_REALTIME deadline, which is also what the host's sem_timedwait takes. */
static uint64_t h_sem_timedwait(uint64_t sem, uint64_t timeout, uint64_t c, uint64_t d,
                                uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    uint64_t h = sem_slot(sem);
    if (!h) {
        sem_report_miss("sem_timedwait", sem);
        *guest_errno() = EINVAL;
        return (uint64_t)-1;
    }
    struct timespec ts;
    if (!timeout || !p2_hle_guest_pointer(timeout, sizeof(ts))) {
        *guest_errno() = EFAULT;
        return (uint64_t)-1;
    }
    memcpy(&ts, (const void *)(uintptr_t)timeout, sizeof(ts));
    while (sem_timedwait(&g_sems[h - 1].sem, &ts) != 0) {
        if (errno == EINTR)
            continue;
        *guest_errno() = ps4_errno(errno);
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t h_error(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)guest_errno();
}

static uint64_t h_sem_trywait(uint64_t sem, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    uint64_t h = sem_slot(sem);
    if (!h) {
        *guest_errno() = EINVAL;
        return (uint64_t)-1;
    }
    if (sem_trywait(&g_sems[h - 1].sem) == 0)
        return 0;
    *guest_errno() = EAGAIN;
    return (uint64_t)-1;
}

static uint64_t h_sem_post(uint64_t sem, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    uint64_t h = sem_slot(sem);
    if (h)
        g_sems[h - 1].posts++;
    if (h && g_sems[h - 1].posts == 0ul)
        fprintf(stderr, "[sync] sem slot %llu (guest 0x%llx): first post by host tid %ld, guest "
                        "caller 0x%llx\n",
                (unsigned long long)h, (unsigned long long)sem, (long)syscall(SYS_gettid),
                (unsigned long long)p2_guest_active_caller());
    if (!h || sem_post(&g_sems[h - 1].sem) != 0) {
        *guest_errno() = EINVAL;
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t h_sem_destroy(uint64_t sem, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    uint64_t h = sem_slot(sem);
    if (!h) {
        *guest_errno() = EINVAL;
        return (uint64_t)-1;
    }
    sem_destroy(&g_sems[h - 1].sem);
    g_sems[h - 1].used = 0;
    *(uint64_t *)(uintptr_t)sem = 0;
    return 0;
}


/* __stack_chk_fail(): the guest's own stack-protector trip. The import used to
 * answer 0, which let the guest continue into whatever followed the call and jump
 * to a data address (2026-12-05: rip 0x7fde51000a00, a heap block). A canary
 * mismatch is fatal by definition, so it is reported and the run stops. */
static uint64_t h_stack_chk_fail(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    unsigned done = 0, unanswered = 0;
    p2_hle_stats(&done, &unanswered);
    /* The caller is the guest instruction after the trip's `call`, and the last
     * guest rbp is the frame whose canary failed: both are what a later pass needs
     * to tell a clobbered local from a real overflow. The two sides of the
     * comparison are printed too: the image's guard object (`__stack_chk_guard` at
     * guest 0xc51620, which the guest compares against) and the copy that frame
     * saved at rbp-0x28, plus this thread's TCB and the guard inside it. A matching
     * pair with a wrong saved slot means the slot was overwritten; a moved guard
     * object means the object itself changed under the frame. */
    const uint64_t rbp = p2_guest_last_rbp();
    const uint64_t fs = p2_guest_fs_get();
    uint64_t lo = 0, hi = 0, guard_ptr = 0, guard = 0, saved = 0, fs_canary = 0;
    p2_hle_guest_range(&lo, &hi);
    if (lo && lo + 0xc51628u <= hi)
        guard_ptr = *(const uint64_t *)(uintptr_t)(lo + 0xc51620u);
    if (guard_ptr && p2_hle_guest_pointer(guard_ptr, 8))
        guard = *(const uint64_t *)(uintptr_t)guard_ptr;
    if (rbp > 0x28 && p2_hle_guest_pointer(rbp - 0x28, 8))
        saved = *(const uint64_t *)(uintptr_t)(rbp - 0x28);
    if (fs && p2_hle_guest_pointer(fs + 0x28, 8))
        fs_canary = *(const uint64_t *)(uintptr_t)(fs + 0x28);
    fprintf(stderr,
            "[hle] __stack_chk_fail: the guest's stack protector tripped at guest 0x%llx "
            "(frame rbp 0x%llx, thread %ld); guard object 0x%llx = 0x%llx, saved at rbp-0x28 = "
            "0x%llx, fs 0x%llx canary 0x%llx; stopping (%u import call(s) served, %u answered 0)\n",
            (unsigned long long)p2_guest_active_caller(), (unsigned long long)rbp,
            (long)syscall(SYS_gettid),
            (unsigned long long)guard_ptr, (unsigned long long)guard,
            (unsigned long long)saved, (unsigned long long)fs, (unsigned long long)fs_canary,
            done, unanswered);
    fflush(NULL);
    _exit(70);
    return 0;
}


/* scePthreadCondattrInit/Destroy: the condition attribute is an opaque word the
 * engine only passes back to scePthreadCondInit, which accepts it as-is. */
static uint64_t h_condattr(uint64_t attr, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (attr && p2_hle_guest_writable(attr, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)attr = 0;
    return 0;
}

/* scePthreadGetthreadid(): a stable identifier per host thread, which is what the
 * guest uses it for (log lines and map keys). */
static uint64_t h_pthread_getthreadid(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return guest_thread_id();
}

/* Event queues: create, delete, wait, and the registrations the graphics and
 * display layers hand their completions to.
 *
 * Measured use on this guest. sceKernelCreateEqueue is called from guest 0x3a0f1a
 * (stub 241) immediately before the display is opened, sceKernelDeleteEqueue is
 * imported at stub 237, and sceKernelWaitEqueue (stub 245) is called from guest
 * 0x3a2801 by the display wait, with exactly these arguments:
 *
 *   rdi = *(rbx+0x6118)   the handle create returned
 *   rsi = rbp-0x88        the SceKernelEvent the guest wants filled
 *   edx = 1               one event
 *   rcx = rbp-0x8c        where the delivered count is stored
 *   r8  = NULL            no timeout, so the wait blocks until something happens
 *
 * The event is the guest's own SceKernelEvent, 0x20 bytes (the frame lays it out
 * from rbp-0x88 to rbp-0x68, where the flip status starts):
 *
 *   0x00 ident u64 | 0x08 filter s16 | 0x0a flags u16
 *   0x0c fflags u32 | 0x10 data u64 | 0x18 udata u64
 *
 * The wait blocks on the queue's condition variable until an export posts a
 * completion, and reports what the reference kernel reports: 0 with the delivered
 * count on an event, ETIMEDOUT with count 0 when the guest's timeout expires, and
 * the PS4 error numbers for a bad handle, a bad buffer and a bad count. Nothing
 * here invents an event: this file only stores what a producer posted, and the
 * producers are real guest actions (sceGnmSubmitDone retiring the submission the
 * guest just closed, sceVideoOutSubmitFlip presenting the buffer it was given).
 */
#define P2_MAX_EQUEUES 8
#define P2_EQUEUE_RING 64
#define P2_EQUEUE_IDENTS 16
#define P2_EQUEUE_USERS 16

/* The PS4 kernel errors the wait reports. The guest branches on the return value
 * and formats it in its own log strings, so the numbers are the ones its messages
 * document rather than this runtime's -1. */
#define P2_KERNEL_ERROR_ENOMEM 0x8002000Cull
#define P2_KERNEL_ERROR_EBADF 0x80020009ull
#define P2_KERNEL_ERROR_EFAULT 0x8002000Eull
#define P2_KERNEL_ERROR_EINVAL 0x80020016ull
#define P2_KERNEL_ERROR_ETIMEDOUT 0x8002003Cull

typedef struct {
    uint64_t ident;
    uint64_t udata;
    int edge;
} p2_equeue_user;

typedef struct {
    int used;
    p2_equeue_event ev[P2_EQUEUE_RING];
    uint32_t head, tail;
    uint64_t idents[P2_EQUEUE_IDENTS]; /* sceGnmAddEqEvent subscriptions */
    unsigned nidents;
    p2_equeue_user users[P2_EQUEUE_USERS]; /* user/file event registrations */
    unsigned nusers;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} p2_equeue_slot;

static p2_equeue_slot g_equeues[P2_MAX_EQUEUES];
static pthread_mutex_t g_equeue_table = PTHREAD_MUTEX_INITIALIZER;

/* Totals for the harness report: how many waits ran and how many of them were
 * woken by a completion, so a boot log states the wait path's behaviour. */
static unsigned long g_eq_waits, g_eq_wakes;
void p2_equeue_stats(unsigned long *waits, unsigned long *wakes)
{
    if (waits)
        *waits = g_eq_waits;
    if (wakes)
        *wakes = g_eq_wakes;
}

/* P2_EQ_LOG: prints what each wait returned and how many of them were woken by a
 * completion, so a boot report can show the wait path working instead of claiming
 * it does. */
static int p2_eq_log(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_EQ_LOG");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

static p2_equeue_slot *equeue_of(uint64_t handle)
{
    pthread_mutex_lock(&g_equeue_table);
    p2_equeue_slot *q = NULL;
    if (handle >= 1 && handle <= P2_MAX_EQUEUES && g_equeues[handle - 1].used)
        q = &g_equeues[handle - 1];
    pthread_mutex_unlock(&g_equeue_table);
    return q;
}

/* Appends one event and wakes every waiter. A full ring drops the event rather
 * than growing without bound, which is the kernel's own backpressure and keeps a
 * guest that never waits from exhausting this runtime's memory. */
int p2_equeue_post(uint64_t handle, const p2_equeue_event *ev)
{
    p2_equeue_slot *q = equeue_of(handle);
    if (!q || !ev)
        return 0;
    int posted = 0;
    pthread_mutex_lock(&q->lock);
    uint32_t next = (q->tail + 1) % P2_EQUEUE_RING;
    if (next != q->head) {
        q->ev[q->tail] = *ev;
        q->tail = next;
        posted = 1;
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->lock);
    return posted;
}

/* Delivers one completion to every queue that named `ident` in
 * sceGnmAddEqEvent. Returns the number of queues it reached, so a caller can tell
 * "the guest is waiting for this" from "nothing is listening". */
unsigned p2_equeue_post_subscribed(uint64_t ident, int16_t filter, uint64_t data)
{
    unsigned posted = 0;
    for (unsigned i = 1; i <= P2_MAX_EQUEUES; i++) {
        p2_equeue_slot *q = equeue_of(i);
        if (!q)
            continue;
        int subscribed = 0;
        pthread_mutex_lock(&q->lock);
        for (unsigned k = 0; k < q->nidents; k++)
            if (q->idents[k] == ident)
                subscribed = 1;
        pthread_mutex_unlock(&q->lock);
        if (!subscribed)
            continue;
        p2_equeue_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.ident = ident;
        ev.filter = filter;
        ev.flags = 1; /* SCE_KERNEL_EVFILT_ADD */
        ev.data = data;
        if (p2_equeue_post(i, &ev))
            posted++;
    }
    return posted;
}

/* sceKernelCreateEqueue(SceKernelEqueue *eq, const char *name) */
static uint64_t h_create_equeue(uint64_t out, uint64_t name, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)name; (void)c; (void)d; (void)e; (void)f;
    if (!out || !p2_hle_guest_writable(out, sizeof(uint32_t)))
        return P2_KERNEL_ERROR_EFAULT;
    int slot = -1;
    pthread_mutex_lock(&g_equeue_table);
    for (int i = 0; i < P2_MAX_EQUEUES; i++) {
        if (!g_equeues[i].used) {
            p2_equeue_slot *q = &g_equeues[i];
            pthread_mutex_init(&q->lock, NULL);
            pthread_cond_init(&q->cond, NULL);
            q->head = q->tail = 0;
            q->nidents = 0;
            q->nusers = 0;
            q->used = 1;
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_equeue_table);
    if (slot < 0)
        return P2_KERNEL_ERROR_ENOMEM;
    *(uint32_t *)(uintptr_t)out = (uint32_t)(slot + 1);
    fprintf(stderr, "[hle] sceKernelCreateEqueue -> handle %d\n", slot + 1);
    return 0;
}

/* sceKernelDeleteEqueue(SceKernelEqueue eq) */
static uint64_t h_delete_equeue(uint64_t handle, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_equeue_table);
    if (handle < 1 || handle > P2_MAX_EQUEUES || !g_equeues[handle - 1].used) {
        pthread_mutex_unlock(&g_equeue_table);
        return P2_KERNEL_ERROR_EBADF;
    }
    p2_equeue_slot *q = &g_equeues[handle - 1];
    pthread_mutex_lock(&q->lock);
    q->used = 0;
    q->head = q->tail = 0;
    q->nidents = 0;
    q->nusers = 0;
    /* A thread waiting on this queue has to come out of the wait: the handle it
     * holds no longer names a queue and it would never be woken otherwise. */
    pthread_cond_broadcast(&q->cond);
    pthread_mutex_unlock(&q->lock);
    pthread_mutex_unlock(&g_equeue_table);
    return 0;
}

/* sceKernelWaitEqueue(SceKernelEqueue eq, SceKernelEvent *ev, int num, int *out,
 *                     SceKernelUseconds *timeout) */
static uint64_t h_wait_equeue(uint64_t handle, uint64_t events, uint64_t num, uint64_t out,
                              uint64_t timeout, uint64_t f)
{
    (void)f;
    int32_t count_wanted = (int32_t)num;
    if (out && p2_hle_guest_writable(out, sizeof(int32_t)))
        *(int32_t *)(uintptr_t)out = 0;
    if (count_wanted < 1)
        return P2_KERNEL_ERROR_EINVAL;
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return P2_KERNEL_ERROR_EBADF;
    if (!events ||
        !p2_hle_guest_writable(events, (uint64_t)count_wanted * sizeof(p2_equeue_event)) || !out)
        return P2_KERNEL_ERROR_EFAULT;

    struct timespec deadline;
    int have_deadline = 0;
    int poll = 0;
    if (timeout && p2_hle_guest_pointer(timeout, sizeof(uint32_t))) {
        uint32_t us = *(const uint32_t *)(uintptr_t)timeout;
        have_deadline = 1;
        poll = us == 0;
        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0)
            return P2_KERNEL_ERROR_EFAULT;
        deadline.tv_sec += (time_t)(us / 1000000u);
        deadline.tv_nsec += (long)(us % 1000000u) * 1000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    int delivered = 0;
    pthread_mutex_lock(&q->lock);
    for (;;) {
        if (q->head != q->tail)
            break;
        if (poll)
            break;
        if (!have_deadline) {
            /* No timeout: block until a producer posts or the queue is deleted. */
            if (pthread_cond_wait(&q->cond, &q->lock) != 0)
                break;
            continue;
        }
        if (pthread_cond_timedwait(&q->cond, &q->lock, &deadline) != 0)
            break; /* ETIMEDOUT */
    }
    while (delivered < count_wanted && q->head != q->tail) {
        memcpy((void *)(uintptr_t)(events + (uint64_t)delivered * sizeof(p2_equeue_event)),
               &q->ev[q->head], sizeof(p2_equeue_event));
        q->head = (q->head + 1) % P2_EQUEUE_RING;
        delivered++;
    }
    pthread_mutex_unlock(&q->lock);

    *(int32_t *)(uintptr_t)out = delivered;
    g_eq_waits++;
    if (delivered > 0)
        g_eq_wakes++;
    if (p2_eq_log()) {
        static unsigned long waits, wakes;
        waits++;
        if (delivered > 0)
            wakes++;
        if (waits <= 12 || waits % 4096 == 0)
            fprintf(stderr, "[eq] wait #%lu on queue %llu: %d event(s), %lu wake(s) so far\n", waits,
                    (unsigned long long)handle, delivered, wakes);
    }
    return delivered > 0 ? 0 : P2_KERNEL_ERROR_ETIMEDOUT;
}

/* sceKernelAddUserEvent(SceKernelEqueue eq, int id) / ...Edge: the guest asks the
 * queue to report the user event `id` when it is triggered. The registration is
 * the state sceKernelTriggerUserEvent later reads, so this is not a no-op. */
static uint64_t h_add_user_event(uint64_t handle, uint64_t id, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return P2_KERNEL_ERROR_EBADF;
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    if (q->nusers < P2_EQUEUE_USERS) {
        q->users[q->nusers].ident = id;
        q->users[q->nusers].udata = 0;
        q->users[q->nusers].edge = 0;
        q->nusers++;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);
    return ok ? 0 : P2_KERNEL_ERROR_ENOMEM;
}

static uint64_t h_add_user_event_edge(uint64_t handle, uint64_t id, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    uint64_t rc = h_add_user_event(handle, id, c, d, e, f);
    if (rc != 0)
        return rc;
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return P2_KERNEL_ERROR_EBADF;
    pthread_mutex_lock(&q->lock);
    for (unsigned i = 0; i < q->nusers; i++)
        if (q->users[i].ident == id)
            q->users[i].edge = 1;
    pthread_mutex_unlock(&q->lock);
    return 0;
}

/* sceKernelTriggerUserEvent(SceKernelEqueue eq, int id, void *udata): deliver the
 * registrations that name `id`. Nothing is delivered for an id that was never
 * registered, which is the difference between a real trigger and a wake-up. */
static uint64_t h_trigger_user_event(uint64_t handle, uint64_t id, uint64_t udata, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return P2_KERNEL_ERROR_EBADF;
    p2_equeue_user matched[P2_EQUEUE_USERS];
    unsigned n = 0;
    pthread_mutex_lock(&q->lock);
    for (unsigned i = 0; i < q->nusers; i++)
        if (q->users[i].ident == id)
            matched[n++] = q->users[i];
    pthread_mutex_unlock(&q->lock);
    for (unsigned i = 0; i < n; i++) {
        p2_equeue_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.ident = matched[i].ident;
        ev.filter = -11; /* SCE_KERNEL_EVFILT_USER */
        ev.flags = 1;
        ev.udata = udata ? udata : matched[i].udata;
        p2_equeue_post(handle, &ev);
    }
    return n ? 0 : P2_KERNEL_ERROR_EINVAL;
}

/* sceKernelAddFileEvent(SceKernelEqueue eq, int fd, u32 fflags, void *udata): the
 * file layer has no asynchronous completion yet, so the registration is recorded
 * and nothing fires it. Reported as registered so a caller can see the difference
 * between "queued" and "unknown". */
static uint64_t h_add_file_event(uint64_t handle, uint64_t fd, uint64_t fflags, uint64_t udata,
                                 uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return P2_KERNEL_ERROR_EBADF;
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    if (q->nusers < P2_EQUEUE_USERS) {
        q->users[q->nusers].ident = (uint64_t)(uint32_t)fd;
        q->users[q->nusers].udata = udata;
        q->users[q->nusers].edge = (int)(fflags & 1u);
        q->nusers++;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);
    return ok ? 0 : P2_KERNEL_ERROR_ENOMEM;
}

/* Used by libSceGnmDriver's sceGnmAddEqEvent: the queue is told which completion
 * ident it is waiting for, and p2_equeue_post_subscribed delivers exactly that
 * ident, so the wait above is woken by the submission the guest closed. */
int p2_equeue_subscribe(uint64_t handle, uint64_t ident)
{
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return 0;
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    if (q->nidents < P2_EQUEUE_IDENTS) {
        q->idents[q->nidents++] = ident;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);
    return ok;
}

/* sceGnmDeleteEqEvent's half: drop one ident from the queue's subscription list. */
int p2_equeue_unsubscribe(uint64_t handle, uint64_t ident)
{
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return 0;
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    for (unsigned i = 0; i < q->nidents; i++) {
        if (q->idents[i] == ident) {
            q->idents[i] = q->idents[q->nidents - 1];
            q->nidents--;
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&q->lock);
    return ok;
}

/* sceGnmGetEqEventType's question: was this ident registered on this queue? */
int p2_equeue_subscribed(uint64_t handle, uint64_t ident)
{
    p2_equeue_slot *q = equeue_of(handle);
    if (!q)
        return 0;
    int found = 0;
    pthread_mutex_lock(&q->lock);
    for (unsigned i = 0; i < q->nidents; i++)
        found |= q->idents[i] == ident;
    pthread_mutex_unlock(&q->lock);
    return found;
}

/* Thread-local storage keys. The destructor the guest passes is guest code and
 * this runtime has no way to call it from a host thread-exit, so the key is made
 * without one; the engine's own cleanup paths still run, they just do not run
 * automatically at thread exit.
 *
 * The host key is kept: scePthreadSetspecific (libkernel
 * 0xF81CD7624A9878B1, 4 calls from guest 0x907693, measured with (1, ptr)) sets
 * a value through it, and before this table existed the created key was
 * discarded - the call reported success while setting nothing. */
#define P2_MAX_KEYS 32
static pthread_key_t g_keys[P2_MAX_KEYS];
static int g_keys_used;

static uint64_t h_pthread_key_create(uint64_t out, uint64_t dtor, uint64_t c, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)dtor; (void)c; (void)d; (void)e; (void)f;
    if (!out || !p2_hle_guest_writable(out, sizeof(uint32_t)))
        return (uint64_t)-1;
    if (g_keys_used >= P2_MAX_KEYS)
        return (uint64_t)-1;
    if (pthread_key_create(&g_keys[g_keys_used], NULL) != 0)
        return (uint64_t)-1;
    *(uint32_t *)(uintptr_t)out = (uint32_t)(g_keys_used + 1);
    g_keys_used++;
    return 0;
}

/* scePthreadSetspecific(key, value) / scePthreadGetspecific(key): the guest key
 * is the 1-based index h_pthread_key_create wrote; the value is the guest's own
 * pointer, stored and returned opaquely on the calling host thread. */
static uint64_t h_pthread_setspecific(uint64_t key, uint64_t value, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (key == 0 || (size_t)key > sizeof(g_keys) / sizeof(g_keys[0]) ||
        (int)key > g_keys_used)
        return (uint64_t)-1;
    if (pthread_setspecific(g_keys[key - 1], (void *)(uintptr_t)value) != 0)
        return (uint64_t)-1;
    return 0;
}

static uint64_t h_pthread_getspecific(uint64_t key, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (key == 0 || (size_t)key > sizeof(g_keys) / sizeof(g_keys[0]) ||
        (int)key > g_keys_used)
        return 0;
    return (uint64_t)(uintptr_t)pthread_getspecific(g_keys[key - 1]);
}

/* scePthreadSetaffinity: a host thread cannot be pinned to the guest's CPU ids
 * meaningfully, and the guest only checks for success. */
static uint64_t h_pthread_setaffinity(uint64_t thread, uint64_t cpus, uint64_t csize, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)thread; (void)cpus; (void)csize; (void)d; (void)e; (void)f;
    return 0;
}

/* Event flags: sceKernelSetEventFlag(event, bits) / ClearEventFlag. The engine's
 * audio and streaming paths use them as a plain bit word with auto-clear. */
static unsigned g_flag_reports;

#define P2_MAX_EVENTS 16
static struct {
    uint64_t bits;
    uint32_t attr;
    int used;
    int cond_ready;
    pthread_cond_t cond;
    unsigned long waits, sets;
    uint64_t guest;
} g_events[P2_MAX_EVENTS];
static pthread_mutex_t g_event_lock = PTHREAD_MUTEX_INITIALIZER;

static int event_index(uint64_t event, int create)
{
    if (!event || event > P2_MAX_EVENTS)
        return -1;
    unsigned i = (unsigned)(event - 1);
    if (!g_events[i].used) {
        if (!create)
            return -1;
        g_events[i].used = 1;
        g_events[i].bits = 0;
    }
    return (int)i;
}

static uint64_t h_set_event_flag(uint64_t event, uint64_t bits, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_event_lock);
    int i = event_index(event, 1);
    if (i >= 0) {
        g_events[i].bits |= bits;
        g_events[i].sets++;
        g_events[i].guest = event;
        pthread_cond_broadcast(&g_events[i].cond);
    }
    pthread_mutex_unlock(&g_event_lock);
    return i >= 0 ? 0 : (uint64_t)-1;
}

static uint64_t h_clear_event_flag(uint64_t event, uint64_t bits, uint64_t c, uint64_t d,
                                   uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_event_lock);
    int i = event_index(event, 0);
    if (i >= 0)
        g_events[i].bits &= ~bits;
    pthread_mutex_unlock(&g_event_lock);
    return i >= 0 ? 0 : (uint64_t)-1;
}

/* A guest string: the name argument of the event-flag calls. Firmware 4.0 moved
 * SceKernelEventFlag to an out-parameter in the *first* slot, so the shape of a
 * create call says which ABI the guest uses (docs/MODULES.md, 2026-12-05). */
static int guest_string(uint64_t addr)
{
    if (!addr || !p2_hle_guest_pointer(addr, 1))
        return 0;
    const unsigned char *s = (const unsigned char *)(uintptr_t)addr;
    for (int i = 0; i < 64; i++) {
        if (!p2_hle_guest_pointer(addr + (uint64_t)i, 1))
            return 0;
        if (s[i] == 0)
            return i > 0;
        if (s[i] < 0x20 || s[i] > 0x7e)
            return 0;
    }
    return 0;
}

/* sceKernelCreateEventFlag. Two shapes are in use:
 *   pre-4.0   (const char *name, uint32_t attr, uint32_t bits, SceKernelEventFlag *out)
 *   4.0 and later (SceKernelEventFlag *out, const char *name, uint32_t attr, uint32_t bits)
 * The guest here uses the second: it calls
 * `sceKernelCreateEventFlag(obj+0x40, 0x4097d516 "AkEvent", 0x20, ...)` from guest
 * 0x6a7915-era code, and the worker reads the handle back from obj+0x40. Reading
 * `out` from the fourth slot failed the writability check, answered -1, and the
 * worker then had no event flag: sceKernelWaitEventFlag(0x0, 1, 0x12) answered -1
 * on every pass, the thread spun through its loop and dereferenced fields of an
 * object the main thread had not finished filling (2026-12-05). The shape is
 * decided by the arguments: only a name pointer is a guest string. */
static uint64_t h_create_event_flag(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                    uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    uint64_t out, attr, bits;
    char flag_name[64] = {0};
    int named = guest_string(a2);
    if (named)
        snprintf(flag_name, sizeof(flag_name), "%s", (const char *)(uintptr_t)a2);
    if (named) {
        out = a1;
        attr = a3;
        bits = a4;
    } else {
        out = a4;
        attr = a2;
        bits = a3;
    }
    /* This guest only needs the seed value it passes in `bits`; the name is not
     * used (the runtime's handles are small indexes, not named objects). */
    if (!out || !p2_hle_guest_writable(out, sizeof(uint32_t)))
        return (uint64_t)-1;
    pthread_mutex_lock(&g_event_lock);
    int slot = -1;
    for (int i = 0; i < P2_MAX_EVENTS; i++) {
        if (!g_events[i].used) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        /* A condition variable belongs to its slot for the lifetime of the process:
         * a flag can be created, waited on and deleted while another thread is still
         * inside a wait, and destroying or re-initialising it underneath that waiter
         * was a use-after-destroy that showed up as glibc aborting (2026-12-05). The
         * slot is reused, the condition variable never is. */
        if (!g_events[slot].cond_ready) {
            pthread_cond_init(&g_events[slot].cond, NULL);
            g_events[slot].cond_ready = 1;
        }
        g_events[slot].used = 1;
        g_events[slot].bits = bits;
        g_events[slot].attr = (uint32_t)attr;
    }
    pthread_mutex_unlock(&g_event_lock);
    if (slot < 0)
        return (uint64_t)-1;
    uint64_t handle = (uint64_t)slot + 1;
    /* The guest stores this handle in an 8-byte object field and passes the whole
     * word back to wait/set/clear, so the upper half has to be cleared here: a
     * 4-byte store into a field that still held a pointer left the engine waiting
     * on 0x7f....00000001. */
    if (p2_hle_guest_writable(out, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)out = handle;
    else
        *(uint32_t *)(uintptr_t)out = (uint32_t)handle;
    /* The BankManager gate: this and the wait below are the two calls that say the
     * engine's worker really has its flag (docs/BOOTLOG.md). Printed so every run's
     * log shows the gate went through, not just a run with the per-call trace on. */
    if (g_flag_reports < 12) {
        g_flag_reports++;
        fprintf(stderr, "[hle] sceKernelCreateEventFlag(\"%s\", attr 0x%llx) -> handle %llu\n",
                named ? flag_name : "(unnamed)", (unsigned long long)attr,
                (unsigned long long)handle);
    }
    return 0;
}

static uint64_t h_delete_event_flag(uint64_t event, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_event_lock);
    int i = event_index(event, 0);
    if (i >= 0) {
        /* Release the waiters first, then retire the slot. The condition variable and
         * the slot's storage stay alive: a waiter may still be inside the wait and
         * must wake up on its own, find the flag retired and return, not touch memory
         * that was freed or re-initialised under it. */
        g_events[i].used = 0;
        g_events[i].bits = 0;
        g_events[i].attr = 0;
        pthread_cond_broadcast(&g_events[i].cond);
    }
    pthread_mutex_unlock(&g_event_lock);
    return i >= 0 ? 0 : (uint64_t)-1;
}

/* sceKernelWaitEventFlag(event, bits, waitMode, uint64_t *outBits, uint32_t *timeout)
 * waitMode bit 0 selects OR (set) over AND (all bits); 0x10 clears the waited bits
 * and 0x20 clears the whole word on success. A NULL timeout waits forever, which is
 * what the engine's callback thread does. */
static uint64_t h_wait_event_flag(uint64_t event, uint64_t bits, uint64_t mode, uint64_t out_bits,
                                  uint64_t timeout, uint64_t f)
{
    (void)f;
    pthread_mutex_lock(&g_event_lock);
    int i = event_index(event, 1);
    if (i < 0) {
        pthread_mutex_unlock(&g_event_lock);
        return (uint64_t)-1;
    }
    if (!g_events[i].cond_ready) {
        pthread_cond_init(&g_events[i].cond, NULL);
        g_events[i].cond_ready = 1;
    }
    g_events[i].waits++;
    g_events[i].guest = event;
    const int or_mode = (int)(mode & 1);
    for (;;) {
        uint64_t cur = g_events[i].bits;
        int ready = or_mode ? (cur & bits) != 0 : (cur & bits) == bits;
        if (ready) {
            /* SCE_KERNEL_EVF_WAITMODE_CLEAR_ALL is 0x10 and CLEAR_PAT is 0x20; these were
             * swapped until (ec), so a 0x12 wait (OR | CLEAR_ALL) cleared only its pattern and
             * every bit set on the flag stayed for the next waiter. */
            if (mode & 0x10)
                g_events[i].bits = 0;
            else if (mode & 0x20)
                g_events[i].bits &= ~bits;
            pthread_mutex_unlock(&g_event_lock);
            if (out_bits && p2_hle_guest_writable(out_bits, sizeof(uint64_t)))
                *(uint64_t *)(uintptr_t)out_bits = cur;
            if (g_flag_reports < 24) {
                g_flag_reports++;
                fprintf(stderr,
                        "[hle] sceKernelWaitEventFlag(handle %llu, bits 0x%llx, mode 0x%llx) "
                        "-> 0 (satisfied with 0x%llx)\n",
                        (unsigned long long)event, (unsigned long long)bits,
                        (unsigned long long)mode, (unsigned long long)cur);
            }
            return 0;
        }
        if (timeout && p2_hle_guest_pointer(timeout, sizeof(uint32_t))) {
            uint32_t usec = *(const uint32_t *)(uintptr_t)timeout;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t nsec = (uint64_t)ts.tv_nsec + (uint64_t)(usec % 1000000u) * 1000ull;
            ts.tv_sec += (time_t)(usec / 1000000u) + (time_t)(nsec / 1000000000ull);
            ts.tv_nsec = (long)(nsec % 1000000000ull);
            int rc = pthread_cond_timedwait(&g_events[i].cond, &g_event_lock, &ts);
            if (rc == ETIMEDOUT) {
                pthread_mutex_unlock(&g_event_lock);
                return 0x8002003Bull; /* SCE_KERNEL_ERROR_ETIMEDOUT */
            }
        } else {
            pthread_cond_wait(&g_events[i].cond, &g_event_lock);
        }
    }
}

/* sceKernelPollEventFlag: the same test without waiting. */
static uint64_t h_poll_event_flag(uint64_t event, uint64_t bits, uint64_t mode, uint64_t out_bits,
                                  uint64_t d, uint64_t e)
{
    (void)d; (void)e;
    pthread_mutex_lock(&g_event_lock);
    int i = event_index(event, 1);
    if (i < 0) {
        pthread_mutex_unlock(&g_event_lock);
        return (uint64_t)-1;
    }
    uint64_t cur = g_events[i].bits;
    int ready = (mode & 1) ? (cur & bits) != 0 : (cur & bits) == bits;
    if (ready) {
        if (mode & 0x10) /* CLEAR_ALL */
            g_events[i].bits = 0;
        else if (mode & 0x20) /* CLEAR_PAT */
            g_events[i].bits &= ~bits;
    }
    pthread_mutex_unlock(&g_event_lock);
    if (out_bits && p2_hle_guest_writable(out_bits, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)out_bits = cur;
    return ready ? 0 : 0x8002003Bull;
}

/* posix_gettimeofday(OrbisKernelTimeval *tp, OrbisKernelTimezone *tz).
 *
 * The guest's frame pacer calls it 26 times from 0x624b98 and then does
 * `[tv_sec] + 5` and `tv_usec * 1000` to build a 5 ms deadline. It was answering 0
 * without writing anything, so every deadline was computed from zeros and the loop
 * spun; the fields are two s64 (sec, usec) exactly as shadPS4's time.cpp writes
 * them (OrbisKernelTimeval in kernel/time.h). tz is only touched when the guest
 * passes one, and a non-null tp that is not writable is an EFAULT, as upstream. */
static uint64_t h_gettimeofday(uint64_t tp, uint64_t tz, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return (uint64_t)(int64_t)-1;
    if (tp) {
        if (!p2_hle_guest_writable(tp, 16))
            return (uint64_t)(int64_t)-1;
        *(int64_t *)(uintptr_t)tp = (int64_t)now.tv_sec;
        *(int64_t *)(uintptr_t)(tp + 8) = (int64_t)(now.tv_nsec / 1000);
    }
    if (tz) {
        if (!p2_hle_guest_writable(tz, 8))
            return (uint64_t)(int64_t)-1;
        time_t t = now.tv_sec;
        struct tm tm_val;
        localtime_r(&t, &tm_val);
        int64_t dst_sec = tm_val.tm_isdst > 0 ? 3600 : 0;
        int64_t standard = (int64_t)tm_val.tm_gmtoff - dst_sec;
        *(int32_t *)(uintptr_t)tz = (int32_t)(standard / 60);
        *(int32_t *)(uintptr_t)(tz + 4) = (int32_t)(dst_sec / 60);
    }
    return 0;
}

/* posix_clock_gettime(u32 clock_id, OrbisKernelTimespec *ts).
 *
 * shadPS4's kernel/time.cpp serves PROCTIME from the process clock and everything
 * else from the host clock of the matching kind; the guest asks for it once from
 * 0x6989da, so the mapping matters more than the nanosecond. The struct is two s64
 * (sec, nsec). */
static uint64_t h_clock_gettime(uint64_t clock_id, uint64_t ts, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!ts || !p2_hle_guest_writable(ts, 16))
        return (uint64_t)(int64_t)-1;
    clockid_t host = CLOCK_REALTIME;
    switch ((unsigned)clock_id) {
    case 1:  /* ORBIS_CLOCK_VIRTUAL */
    case 2:  /* ORBIS_CLOCK_PROF / PROCTIME */
        host = CLOCK_MONOTONIC;
        break;
    case 4:  /* MONOTONIC */
    case 5:  /* UPTIME */
    case 7:  /* UPTIME_PRECISE */
    case 8:  /* UPTIME_FAST */
    case 11: /* MONOTONIC_PRECISE */
    case 12: /* MONOTONIC_FAST */
        host = CLOCK_MONOTONIC;
        break;
    default: /* REALTIME and the REALTIME_* variants */
        host = CLOCK_REALTIME;
        break;
    }
    struct timespec now;
    if (clock_gettime(host, &now) != 0)
        return (uint64_t)(int64_t)-1;
    *(int64_t *)(uintptr_t)ts = (int64_t)now.tv_sec;
    *(int64_t *)(uintptr_t)(ts + 8) = (int64_t)now.tv_nsec;
    return 0;
}

/* The hand-off report: one line per object the guest waited on, with the releases the
 * runtime supplied, so "waited on and never released" is read from the run. */
/* What each guest thread was launched as, and the head of the context it was handed: the
 * engine's loader stalls with every thread alive, so the context objects are the state that
 * has to be read, not the stacks (2026-12-07, ed). */
void p2_kernel_thread_report(void)
{
    for (int i = 0; i < P2_MAX_THREADS; i++) {
        p2_thread_start *st = &g_thread_starts[i];
        if (!st->entry)
            continue;
        /* Liveness by the thread's own tid: `pthread_kill(t, 0)` answers 0 for a guest thread
         * that has *exited* but not been joined, so the 2026-12-07 (ej) report called every
         * finished worker ALIVE and the stop read as "all workers parked". The kernel drops a
         * task's /proc entry when it exits, so that entry is the honest answer (2026-12-07, ek). */
        int live = g_threads[i].used && g_threads[i].thread &&
                   st->host_tid > 0 && host_task_live(st->host_tid);
        fprintf(stderr, "[thread] %-22s %-5s tid %-8d entry 0x%llx fn 0x%llx ctx 0x%llx\n",
                st->name[0] ? st->name : "(unnamed)", live ? "ALIVE" : "GONE", (int)st->host_tid,
                (unsigned long long)st->entry, (unsigned long long)st->fn,
                (unsigned long long)st->ctx);
        if (st->ctx && p2_hle_guest_pointer(st->ctx, 0x80)) {
            uint64_t d[16];
            memcpy(d, (void *)(uintptr_t)st->ctx, sizeof(d));
            fprintf(stderr, "[thread]   ctx");
            for (int k = 0; k < 16; k++)
                fprintf(stderr, " +%02x=0x%llx", k * 8, (unsigned long long)d[k]);
            fprintf(stderr, "\n");
            /* The decompression body (0x624b40) locks ctx+0x30, tests the dword at ctx+0x40
             * and the byte at ctx+0x60; those three are what its loop is waiting on. */
            fprintf(stderr, "[thread]   decompression state: lock ctx+0x30, flag ctx+0x40=0x%x, "
                            "stop byte ctx+0x60=0x%x\n",
                    *(unsigned *)(uintptr_t)(st->ctx + 0x40),
                    *(unsigned char *)(uintptr_t)(st->ctx + 0x60));
        }
    }
}

void p2_kernel_sync_report(void)
{
    unsigned shown = 0;
    for (unsigned i = 0; i < P2_MAX_SEM; i++) {
        if (!g_sems[i].used || (!g_sems[i].waits && !g_sems[i].posts))
            continue;
        fprintf(stderr, "[sync] sem slot %u (guest 0x%llx): %lu wait(s), %lu post(s)%s\n", i + 1,
                (unsigned long long)g_sems[i].guest, g_sems[i].waits, g_sems[i].posts,
                g_sems[i].waits && !g_sems[i].posts ? "  NEVER POSTED" : "");
        shown++;
    }
    for (unsigned i = 0; i < P2_MAX_EVENTS; i++) {
        if (!g_events[i].used || (!g_events[i].waits && !g_events[i].sets))
            continue;
        fprintf(stderr, "[sync] event flag %u (guest %llu): %lu wait(s), %lu set(s)%s\n", i + 1,
                (unsigned long long)g_events[i].guest, g_events[i].waits, g_events[i].sets,
                g_events[i].waits && !g_events[i].sets ? "  NEVER SET" : "");
        shown++;
    }
    if (!shown)
        fprintf(stderr, "[sync] no hand-off object saw both waits and releases\n");
}

/* ---- the raw kernel file interface --------------------------------------- *
 *
 * Measured 2026-12-07 (P2_IMPORT_ARGS on a 15 s run): after the last Fios read of
 * `main.rsb` the engine continues the same load through libkernel's own file
 * calls, and every one of them is on this interface:
 *
 *   sceKernelOpen("/app0/game_data/main.rsb", 0, 0)   from guest 0x9136d9
 *   sceKernelLseek(fd, 0x88eab000, 0)                 from guest 0x91370d
 *   sceKernelRead(fd, 0x207ef4c0, 0x2c)               from guest 0x913840
 *   sceKernelClose(fd)                                from guest 0x914624
 *
 * `flags` is 0, which is ORBIS_KERNEL_O_RDONLY (shadPS4 file_system.h); that
 * header's flag values are the host's own bits, which is why shadPS4 passes them to
 * open(2) unchanged, and this file does the same. Because sceKernelOpen answered 0,
 * every later call used fd 0 and the read answered 0 bytes - the load's tail was
 * being told it had reached EOF 17 MiB before the end of a 2.3 GiB bundle.
 *
 * The guest path goes through the same /app0 mount as Fios, and a guest fd is an
 * index into this table plus 3 (0-2 are the standard streams on the guest too), so a
 * guest fd can never name one of the runtime's own host descriptors. Error returns
 * are -errno, the POSIX convention the guest's own libc wrapper around this export
 * expects; only the success path above has been observed, and the error path is
 * limited to what validation and the host call can report.
 */
#define P2_KFILE_MAX 32
#define P2_KFILE_FIRST 3

/* One guest descriptor table for files and sockets (modules.h): the guest passes the
 * number `sceNetSocket` returned to `libScePosix.bind`/`recvfrom`/`send`, so the two
 * interfaces must agree on what a descriptor means. */
static struct {
    int host;
    char guest[P2_PATH_MAX];
    int used;
} g_kfile[P2_KFILE_MAX];
static pthread_mutex_t g_kfile_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_kfile_calls;

int p2_guest_fd_host(int fd)
{
    if (fd < P2_KFILE_FIRST || fd >= P2_KFILE_FIRST + P2_KFILE_MAX)
        return -1;
    int host = -1;
    pthread_mutex_lock(&g_kfile_lock);
    if (g_kfile[fd - P2_KFILE_FIRST].used)
        host = g_kfile[fd - P2_KFILE_FIRST].host;
    pthread_mutex_unlock(&g_kfile_lock);
    return host;
}

int p2_guest_fd_add(int host_fd, const char *name)
{
    if (host_fd < 0)
        return -1;
    pthread_mutex_lock(&g_kfile_lock);
    int slot = -1;
    for (int i = 0; i < P2_KFILE_MAX; i++)
        if (!g_kfile[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        pthread_mutex_unlock(&g_kfile_lock);
        return -1;
    }
    g_kfile[slot].host = host_fd;
    g_kfile[slot].used = 1;
    snprintf(g_kfile[slot].guest, sizeof(g_kfile[slot].guest), "%s", name ? name : "");
    pthread_mutex_unlock(&g_kfile_lock);
    return slot + P2_KFILE_FIRST;
}

int p2_guest_fd_drop(int fd)
{
    if (fd < P2_KFILE_FIRST || fd >= P2_KFILE_FIRST + P2_KFILE_MAX)
        return -1;
    pthread_mutex_lock(&g_kfile_lock);
    if (!g_kfile[fd - P2_KFILE_FIRST].used) {
        pthread_mutex_unlock(&g_kfile_lock);
        return -1;
    }
    int host = g_kfile[fd - P2_KFILE_FIRST].host;
    g_kfile[fd - P2_KFILE_FIRST].used = 0;
    g_kfile[fd - P2_KFILE_FIRST].host = -1;
    g_kfile[fd - P2_KFILE_FIRST].guest[0] = '\0';
    pthread_mutex_unlock(&g_kfile_lock);
    return host;
}

static int kfile_log(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_TRIE_DBG");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

/* The host descriptor behind a guest fd, or -1. */
static int kfile_host(int fd)
{
    if (fd < P2_KFILE_FIRST || fd >= P2_KFILE_FIRST + P2_KFILE_MAX)
        return -1;
    int host = -1;
    pthread_mutex_lock(&g_kfile_lock);
    if (g_kfile[fd - P2_KFILE_FIRST].used)
        host = g_kfile[fd - P2_KFILE_FIRST].host;
    pthread_mutex_unlock(&g_kfile_lock);
    return host;
}

/* sceKernelOpen(const char *path, int flags, u16 mode) -> fd or a negative error. */
static uint64_t h_kernel_open(uint64_t path, uint64_t flags, uint64_t mode, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!path || !p2_hle_guest_pointer(path, 1))
        return (uint64_t)(int64_t)-14; /* EFAULT */
    char guest[P2_PATH_MAX];
    size_t n = 0;
    for (; n + 1 < sizeof(guest); n++) {
        if (!p2_hle_guest_pointer(path + n, 1))
            return (uint64_t)(int64_t)-14;
        guest[n] = *(const char *)(uintptr_t)(path + n);
        if (!guest[n])
            break;
    }
    guest[n] = '\0';

    char host_path[P2_PATH_MAX];
    const char *host = p2_runtime_resolve_global(guest, host_path, sizeof(host_path));
    if (!host)
        return (uint64_t)(int64_t)-2; /* ENOENT: outside the mount */

    int host_fd = open(host, (int)flags, (mode_t)mode);
    if (host_fd < 0) {
        if (kfile_log())
            fprintf(stderr, "[kfile] open(\"%s\") -> %s\n", guest, strerror(errno));
        return (uint64_t)(int64_t)-errno;
    }

    int slot = p2_guest_fd_add(host_fd, guest);
    if (slot < 0) {
        close(host_fd);
        return (uint64_t)(int64_t)-24; /* EMFILE */
    }

    g_kfile_calls++;
    if (kfile_log())
        fprintf(stderr, "[kfile] open(\"%s\", flags 0x%llx) -> fd %d (host %d)\n", guest,
                (unsigned long long)flags, slot, host_fd);
    return (uint64_t)(int64_t)slot;
}

/* sceKernelLseek(int fd, int64_t offset, int whence) -> the new offset or -(errno). */
static uint64_t h_kernel_lseek(uint64_t fd, uint64_t offset, uint64_t whence, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = kfile_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-9; /* EBADF */
    off_t r = lseek(host, (off_t)(int64_t)offset, (int)whence);
    if (r < 0)
        return (uint64_t)(int64_t)-errno;
    if (kfile_log())
        fprintf(stderr, "[kfile] lseek(fd %d, 0x%llx, %llu) -> 0x%llx\n", (int)(int64_t)fd,
                (unsigned long long)offset, (unsigned long long)whence, (unsigned long long)r);
    return (uint64_t)(int64_t)r;
}

/* sceKernelRead(int fd, void *buf, size_t nbytes) -> bytes read or -(errno).
 *
 * The destination is validated before the read, so an unwritable guest buffer is an
 * EFAULT rather than a host fault, and the read goes straight into guest memory (no
 * copy in between, as the rest of this port does for file data). */
static uint64_t h_kernel_read(uint64_t fd, uint64_t buf, uint64_t nbytes, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = kfile_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-9; /* EBADF */
    if (!buf || (nbytes && !p2_hle_guest_writable(buf, nbytes)))
        return (uint64_t)(int64_t)-14; /* EFAULT */
    ssize_t got = read(host, (void *)(uintptr_t)buf, (size_t)nbytes);
    if (got < 0)
        return (uint64_t)(int64_t)-errno;
    if (kfile_log())
        fprintf(stderr, "[kfile] read(fd %d, 0x%llx, 0x%llx) -> %lld\n", (int)(int64_t)fd,
                (unsigned long long)buf, (unsigned long long)nbytes, (long long)got);
    return (uint64_t)(int64_t)got;
}

/* sceKernelClose(int fd) -> 0 or -(errno). */
static uint64_t h_kernel_close(uint64_t fd, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int want = (int)(int64_t)fd;
    int host = p2_guest_fd_drop(want);
    if (host < 0)
        return (uint64_t)(int64_t)-9; /* EBADF */
    int r = close(host);
    if (r < 0)
        return (uint64_t)(int64_t)-errno;
    if (kfile_log())
        fprintf(stderr, "[kfile] close(fd %d)\n", want);
    return 0;
}


/* sceRecvFrom lives in libnet.c, with the rest of the socket surface, because it needs
 * the same descriptor translation and sockaddr layout as `sceNetSendto` and `bind`. */

/* pthread_setschedparam(thread, policy, const struct sched_param *): accepted and
 * reported as applied. A host thread cannot be given the guest's policy/priority pair
 * under this process (the same reason scePthreadSetaffinity records), and the guest's
 * own scheduler decisions still hold because every guest thread is a real host thread.
 * Answering failure would make callers that treat a non-zero return as fatal exit a
 * path they do not have to on a console. */
static uint64_t h_schedparam_accept(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

/* __stack_chk_guard (libkernel NID 0x7FBB8EC58F663355) is a *data* export, not a
 * function: the guest's stack protector loads the canary through the import's GOT
 * slot (`mov __stack_chk_guard@GOTPCREL(%rip),%rax; mov (%rax),%rax`) and stores
 * it in every frame that uses `-fstack-protector`, then compares it before the
 * `ret` and calls `__stack_chk_fail` (`0x3AEDE22F569BBE78`, implemented above) on a
 * mismatch. Serving it as a call stub handed the guest the *address of a thunk* to
 * dereference, so the canary it saved was the first eight bytes of our stub code
 * (2026-12-10, `[reloc] data import libkernel 0x7fbb8ec58f663355 (f7uOxY9mM1U) is
 * not implemented`). GPCS4 lists the same NID as the `__stack_chk_guard` data
 * object (`third_party/refs/GPCS4/GPCS4/SceModules/SceLibkernel/
 * sce_libkernel_export.cpp:14`), which is the reference for this entry.
 *
 * The port cannot offer a console's secret, and it does not need one: the guard's
 * only job is to be a value that a guest function writes and reads back unchanged.
 * It is one fixed non-zero word so a mismatch is still caught, a debugger sees a
 * recognisable constant, and two runs behave identically. A zero guard would make
 * a smashed frame that happened to hold zero pass, so zero is not used. */
static uint64_t p2_stack_chk_guard_word[2] = { 0x53594d5048ff2a10ull, 0x0ull };

const p2_hle_data_export p2_hle_libkernel_data[] = {
    {"libkernel", 0x7FBB8EC58F663355ull, "__stack_chk_guard", p2_stack_chk_guard_word},
    {NULL, 0, NULL, NULL},
};

const p2_hle_export p2_hle_libkernel[] = {
    {"libkernel", 0x253BC17E58586B34ull, "sceKernelWaitEventFlag", h_wait_event_flag},
    {"libkernel", 0x9B9FF66EC35FBFBBull, "scePthreadCondattrInit", h_condattr},
    {"libkernel", 0xC1A3DCC58891DD60ull, "scePthreadCondattrDestroy", h_condattr},
    {"libkernel", 0x108FF9FE396AD9D1ull, "scePthreadGetthreadid", h_pthread_getthreadid},
    {"libkernel", 0x20E9D2BC7CEABBA0ull, "sceKernelSetEventFlag", h_set_event_flag},
    {"libkernel", 0x0F439D14C8E9E3A2ull, "sceKernelCreateEqueue", h_create_equeue},
    {"libkernel", 0x8E91639A0002E401ull, "sceKernelDeleteEqueue", h_delete_equeue},
    {"libkernel", 0x7F3C8C2ACF648A6Dull, "sceKernelWaitEqueue", h_wait_equeue},
    {"libkernel", 0xE11EBF3AF2367040ull, "sceKernelAddUserEvent", h_add_user_event},
    {"libkernel", 0x583B339926D6B839ull, "sceKernelAddUserEventEdge", h_add_user_event_edge},
    {"libkernel", 0x17A7B4930A387279ull, "sceKernelTriggerUserEvent", h_trigger_user_event},
    {"libkernel", 0x706DEDD7938AE0ECull, "sceKernelAddFileEvent", h_add_file_event},
    {"libkernel", 0x81E0DAAA01FD9538ull, "scePthreadKeyCreate", h_pthread_key_create},
    {"libkernel", 0xF81CD7624A9878B1ull, "scePthreadSetspecific", h_pthread_setspecific},
    {"libkernel", 0x7A886DEE640E0A6Aull, "scePthreadGetspecific", h_pthread_getspecific},
    {"libkernel", 0x6EDDC24C12A61B22ull, "scePthreadSetaffinity", h_pthread_setaffinity},
    {"libkernel", 0xEEE8411564404BADull, "sceKernelClearEventFlag", h_clear_event_flag},
    {"libkernel", 0xF26AA5F4E7109DDEull, "sceKernelDeleteEventFlag", h_delete_event_flag},
    {"libkernel", 0x0691686E8509A195ull, "sceKernelCreateEventFlag", h_create_event_flag},
    {"libkernel", 0xF65BE3E438C76620ull, "sceKernelPollEventFlag", h_poll_event_flag},
    {"libScePosix", 0xD13C959383122EDDull, "pthread_cond_init", h_cond_init},
    {"libScePosix", 0x3A9F130466392878ull, "pthread_cond_wait", h_cond_wait},
    {"libScePosix", 0xDBB6C08222663A1Dull, "pthread_cond_timedwait", h_pthread_cond_timedwait},
    {"libScePosix", 0xD8C3B2FAB51FBA14ull, "pthread_cond_signal", h_cond_signal},
    {"libScePosix", 0x9A4C767D584D32C8ull, "pthread_cond_broadcast", h_cond_broadcast},
    {"libScePosix", 0x4575EA8B80AD17CCull, "pthread_cond_destroy", h_cond_destroy},
    /* The POSIX attribute names of the same opaque-word condition attribute
     * (imported at stubs 380/382; init measured once, from guest 0x6604b6). */
    {"libScePosix", 0x98AA13C74DC74560ull, "pthread_condattr_init", h_condattr},
    {"libScePosix", 0x74972E4159FAFC8Cull, "pthread_condattr_destroy", h_condattr},
    {"libkernel", 0xD13C959383122EDDull, "pthread_cond_init", h_cond_init},
    {"libkernel", 0x3A9F130466392878ull, "pthread_cond_wait", h_cond_wait},
    {"libkernel", 0xD8C3B2FAB51FBA14ull, "pthread_cond_signal", h_cond_signal},
    {"libkernel", 0xD936FDDAABA9AE5Dull, "scePthreadCondInit", h_cond_init},
    {"libkernel", 0x83E3D977686269C8ull, "scePthreadCondDestroy", h_cond_destroy},
    {"libkernel", 0x58A0172785C13D0Eull, "scePthreadCondWait", h_cond_wait},
    {"libkernel", 0x06632363199EC35Cull, "scePthreadCondTimedwait", h_cond_timedwait},
    {"libkernel", 0x90387F35FC6032D1ull, "scePthreadCondSignal", h_cond_signal},
    {"libkernel", 0x246823ED4BEB97E0ull, "scePthreadCondBroadcast", h_cond_broadcast},
    {"libkernel", 0x3AEDE22F569BBE78ull, "__stack_chk_fail", h_stack_chk_fail},
    {"libkernel", 0x0F3112F61405E1FEull, "scePthreadAttrSetschedparam", h_attr_setschedparam},
    {"libkernel", 0x1573D61CD93C39FDull, "scePthreadAttrGetschedparam", h_attr_getschedparam},
    {"libkernel", 0xFD6ADEA6BB6ED10Bull, "scePthreadAttrSetdetachstate", h_attr_setdetachstate},
    {"libkernel", 0x7976D44A911A4EC0ull, "scePthreadAttrSetinheritsched", h_attr_setinheritsched},
    {"libkernel", 0xE3E87D133C0A1782ull, "scePthreadAttrSetschedpolicy", h_attr_setschedpolicy},
    {"libkernel", 0xDEAC603387B31130ull, "scePthreadAttrSetaffinity", h_pthread_schedparam},
    {"libkernel", 0xE9482DC15FB4CDBEull, "scePthreadCreate", h_pthread_create},
    /* No arguments, returns a pointer the caller dereferences as an int and
     * compares against EINTR/EAGAIN/ETIMEDOUT: guest 0x907e34..0x907e3c calls it
     * after a failed sem_wait and reads `(%rax)` against 4 and 0x3c. That is
     * `int *__error(void)`, the errno accessor (docs/MODULES.md). */
    {"libkernel", 0xF41703CA43E6A352ull, "__error", h_error},
    {"libkernel", 0x9EC628351CB0C0D8ull, "scePthreadAttrInit", h_pthread_attr_init},
    {"libkernel", 0xEB6282C04326CDC3ull, "scePthreadAttrDestroy", h_pthread_attr_destroy},
    {"libkernel", 0x5135F325B5A18531ull, "scePthreadAttrSetstacksize", h_pthread_attr_setstacksize},
    {"libkernel", 0xA27358F41CA7FD6Full, "scePthreadJoin", h_pthread_join},
    {"libkernel", 0xDE483BAD3D0D408Bull, "scePthreadExit", h_pthread_exit},
    /* The POSIX spelling of the same call: the engine's worker threads end with
     * it (unimplemented until now, so it answered 0 and the thread kept running
     * past its own exit into code that never expects to return: SIGSEGV reading
     * 0x0 at guest 0x4b9a83, 2026-12-06 (dm)). */
    {"libScePosix", 0x149AD3E4BB940405ull, "pthread_exit", h_pthread_exit},
    {"libkernel", 0x688F8E782CFCC6B4ull, "scePthreadSelf", h_pthread_self},
    {"libkernel", 0x4FBDA1CFA7DFAB4Full, "scePthreadYield", h_pthread_yield},
    {"libkernel", 0x3F8D644D6512DC42ull, "scePthreadGetschedparam", h_pthread_schedparam},
    {"libkernel", 0xA084454E3A082DB8ull, "scePthreadSetschedparam", h_pthread_schedparam},
    {"libScePosix", 0x9FCF2FC770B99D6Full, "posix_gettimeofday", h_gettimeofday},
    /* The same implementations under the names libScePosix exports them as. The
     * image imports both spellings; until now only the scePthread and sceKernel
     * names were registered, so a call under the posix spelling answered 0. */
    {"libScePosix", 0x128B51F1ADC049FEull, "pthread_self", h_pthread_self},
    {"libScePosix", 0x41CB5E4706EC9D5Dull, "usleep", h_usleep},
    {"libScePosix", 0x5ECF617620FBB000ull, "pthread_setschedparam", h_schedparam_accept},
    {"libScePosix", 0x94B313F6F240724Dull, "posix_clock_gettime", h_clock_gettime},
    {"libScePosix", 0xA43B8F11FDE6E1F2ull, "sem_init", h_sem_init},
    {"libScePosix", 0x602579746181702Aull, "sem_wait", h_sem_wait},
    /* NID corrected 2026-12-05 (ay): the registration said ...EA, the guest's
     * import and the references (shadPS4 semaphore.cpp, "w5IHyvahg-o") both say
     * ...FA, so every real sem_timedwait call fell through to the
     * unimplemented-import path and read as success without waiting - the exact
     * defect (p) recorded this export as fixing. */
    {"libScePosix", 0xC39207CAF6A183FAull, "sem_timedwait", h_sem_timedwait},
    {"libScePosix", 0x5815B3B1189F0840ull, "sem_trywait", h_sem_trywait},
    {"libScePosix", 0x20A3FCB72A744149ull, "sem_post", h_sem_post},
    {"libScePosix", 0x7035B6DF7440C16Aull, "sem_destroy", h_sem_destroy},
    {"libScePosix", 0x9839A030E19552A8ull, "pthread_mutexattr_settype", h_mutexattr_settype},
    /* The app driver creates its threads through the POSIX names, not
     * scePthreadCreate: attr_init, set*schedparam*, setstacksize, setdetachstate, then
     * pthread_create. Guest 0x654df0 is exactly that sequence (observed calls from
     * 0x654e23..0x654e5b). Answering pthread_create with 0 while creating nothing made
     * the driver believe the thread existed, so the engine's ready handler at 0x642e70
     * never ran and its start-up gate (+0x11) stayed 0 forever. */
    /* The driver creates its thread through the POSIX names, not scePthreadCreate:
     * attr_init, set*schedparam*, setstacksize, setdetachstate, pthread_create — the
     * exact sequence guest 0x654df0 issues (observed calls from 0x654e23..0x654e5b).
     * pthread_create is what starts the thread running the ready handler at guest
     * 0x642e70, the only writer of the engine's start-up byte +0x11. */
    {"libScePosix", 0xC2D92DFED791D6CAull, "pthread_attr_init", h_pthread_attr_init},
    {"libScePosix", 0x7AE291826D159F63ull, "pthread_attr_setschedparam", h_attr_setschedparam},
    {"libScePosix", 0xD90D33EAB9C1AD31ull, "pthread_attr_setstacksize", h_pthread_attr_setstacksize},
    {"libScePosix", 0x13EB72A37969E4BCull, "pthread_attr_setdetachstate", h_attr_setdetachstate},
    {"libScePosix", 0x3B184807C2C1FCF4ull, "pthread_create", h_pthread_create},
    {"libkernel", 0x9839A030E19552A8ull, "pthread_mutexattr_settype", h_mutexattr_settype},
    {"libkernel", 0xA43B8F11FDE6E1F2ull, "sem_init", h_sem_init},
    {"libkernel", 0x602579746181702Aull, "sem_wait", h_sem_wait},
    {"libkernel", 0x20A3FCB72A744149ull, "sem_post", h_sem_post},
    {"libSceSysmodule", 0x83C70CDFD11467AAull, "sceSysmoduleLoadModule", h_sysmodule_load_module},
    {"libkernel", 0x17C6D41F0006DBCEull, "scePthreadMutexattrInit", h_mutexattr_init},
    {"libkernel", 0x88CA7C42913E5CEEull, "scePthreadMutexattrSettype", h_mutexattr_settype},
    {"libkernel", 0xB2658492D8B2C86Dull, "scePthreadMutexattrDestroy", h_mutexattr_destroy},
    {"libkernel", 0x726A3544862F6BDAull, "scePthreadMutexInit", h_mutex_init},
    {"libkernel", 0xF542B5BCB6507EDEull, "scePthreadMutexLock", h_mutex_lock},
    {"libkernel", 0xBA9A15AF330715E1ull, "scePthreadMutexTrylock", h_mutex_trylock},
    {"libkernel", 0x21A7C8D8FC5C3E74ull, "scePthreadMutexTimedlock", h_mutex_timedlock},
    {"libkernel", 0xB67DD5943D211BADull, "scePthreadMutexUnlock", h_mutex_unlock},
    {"libkernel", 0xD8E7F47FEDE68611ull, "scePthreadMutexDestroy", h_mutex_destroy},
    {"libkernel", 0xE99F37B18585940Full, "_exit", h_exit},
    /* sceKernelGettimeofday(OrbisKernelTimeval *tp, OrbisKernelTimezone *tz),
     * NID 0x7A37A471A35036AD, symbol id `ejekcaNQNq0` in the references. The guest
     * calls it once, from guest 0x9138d0. It is the kernel's own spelling of the
     * posix call this file already serves, and OrbisKernelTimeval is the same two
     * s64 (sec, usec) that shadPS4's kernel/time.cpp declares for both, so it is the
     * same handler rather than a second implementation that could drift. */
    {"libkernel", 0x7A37A471A35036ADull, "sceKernelGettimeofday", h_gettimeofday},
    {"libkernel", 0xD46DE51751A0D64Full, "sceKernelOpen", h_kernel_open},
    {"libkernel", 0xA226FBE85FF5D9F9ull, "sceKernelLseek", h_kernel_lseek},
    {"libkernel", 0x0A0E2CAD9E9329B5ull, "sceKernelRead", h_kernel_read},
    {"libkernel", 0x50AD939760D6527Bull, "sceKernelClose", h_kernel_close},
    {"libkernel", 0xE09DAC5099AE1D94ull, "sceKernelGetProcessTime", h_get_process_time},
    {"libkernel", 0xD637D72D15738AC7ull, "sceKernelUsleep", h_usleep},
    {"libkernel", 0xA4EF7A4F0CCE9B91ull, "sceKernelGetDirectMemorySize", h_get_direct_memory_size},
    {"libkernel", 0xAD35F0EB9C662C80ull, "sceKernelAllocateDirectMemory", h_allocate_direct_memory},
    {"libkernel", 0x2FF4372C48C86E00ull, "sceKernelMapDirectMemory", h_map_direct_memory},
    /* The engine's memory manager validates its own pointer with this once per run
     * (guest 0x8e5a98); behaviour recorded in docs/MODULES.md. */
    {"libkernel", 0xAD58D1BC72745FA7ull, "sceKernelVirtualQuery", h_virtual_query},

    /* libScePosix exports the POSIX pthread entry points under their own names;
     * the game's own heap uses them (guest 0x3ae431 locks 0x88(%heap) around every
     * allocation, NID dictionary: EC7D224CE7224CBA = pthread_mutex_lock), so they
     * are the same implementation as the scePthread* wrappers above. */
    {"libScePosix", 0x7501D612C26DA04Eull, "pthread_mutexattr_init", h_mutexattr_init},
    {"libScePosix", 0x1C5EE52B8EB1CE36ull, "pthread_mutexattr_destroy", h_mutexattr_destroy},
    {"libScePosix", 0xB6D1CD7D4FAA0C15ull, "pthread_mutex_init", h_mutex_init},
    {"libScePosix", 0x96D09F686AF62461ull, "pthread_mutex_destroy", h_mutex_destroy},
    {"libScePosix", 0xEC7D224CE7224CBAull, "pthread_mutex_lock", h_mutex_lock},
    {"libScePosix", 0x2BF8D785BB76827Eull, "pthread_mutex_trylock", h_mutex_trylock},
    {"libScePosix", 0xD99F8FA58E826898ull, "pthread_mutex_unlock", h_mutex_unlock},

    {NULL, 0, NULL, NULL},
};
