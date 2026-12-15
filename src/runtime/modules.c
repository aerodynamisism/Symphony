/* The export registry: library + NID -> implementation, plus the process-level
 * state (exit request, atexit handlers) that several modules share. */
#include "runtime/modules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static const p2_hle_export *const kTables[] = {p2_hle_libc, p2_hle_libkernel, p2_hle_fios2,
                                                p2_hle_videoout, p2_hle_netctl, p2_hle_libaudioout,
                                                p2_hle_gnmdriver, p2_hle_systemservice,
                                                p2_hle_userservice, p2_hle_pad, p2_hle_ehexcept,
                                                p2_hle_ajm, p2_hle_commondialog,
                                                p2_hle_savedatadialog, p2_hle_savedata,
                                                p2_hle_npmanager,
                                                p2_hle_appcontent, p2_hle_rtc, p2_hle_libnet,
                                                p2_hle_errordialog,
                                                p2_hle_npwebapi, p2_hle_msgdialog,
                                                p2_hle_npcommerce};
#define P2_HLE_TABLES (sizeof(kTables) / sizeof(kTables[0]))

/* Floating-point-returning exports, kept apart because their result travels in
 * xmm0/xmm1 rather than rax (see modules.h). */
static const p2_hle_fp_export *const kFpTables[] = {p2_hle_libc_fp};
#define P2_HLE_FP_TABLES (sizeof(kFpTables) / sizeof(kFpTables[0]))

/* Data (object) exports, kept apart because their value is an address in the GOT
 * rather than a handler to call (see modules.h). */
static const p2_hle_data_export *const kDataTables[] = {p2_hle_libc_data, p2_hle_libkernel_data};
#define P2_HLE_DATA_TABLES (sizeof(kDataTables) / sizeof(kDataTables[0]))

/* C++ globals register destructors through __cxa_atexit, and this game has
 * thousands of them (3624 registrations in the 2026-12-04 run), so the table
 * grows instead of dropping handlers at a fixed cap. */
static struct {
    void (*fn)(void *);
    void *arg;
} *g_atexit;
static unsigned g_atexit_count;
static unsigned g_atexit_capacity;

static unsigned g_implemented_calls;
static unsigned g_unimplemented_calls;
static int g_exit_requested;
static int g_exit_status;

const p2_hle_export *p2_hle_lookup(const char *library, uint64_t nid)
{
    if (!library || !library[0] || !nid)
        return NULL;
    for (unsigned t = 0; t < P2_HLE_TABLES; t++) {
        for (const p2_hle_export *e = kTables[t]; e->fn; e++) {
            if (e->nid != nid)
                continue;
            if (strcmp(e->library, library) == 0)
                return e;
        }
    }
    return NULL;
}

const p2_hle_fp_export *p2_hle_lookup_fp(const char *library, uint64_t nid)
{
    if (!library || !library[0] || !nid)
        return NULL;
    for (unsigned t = 0; t < P2_HLE_FP_TABLES; t++) {
        for (const p2_hle_fp_export *e = kFpTables[t]; e->fn; e++) {
            if (e->nid != nid)
                continue;
            if (strcmp(e->library, library) == 0)
                return e;
        }
    }
    return NULL;
}

int p2_hle_lookup_data(const char *library, uint64_t nid, uint64_t *address)
{
    if (!library || !library[0] || !nid)
        return 0;
    for (unsigned t = 0; t < P2_HLE_DATA_TABLES; t++) {
        for (const p2_hle_data_export *e = kDataTables[t]; e->object; e++) {
            if (e->nid != nid)
                continue;
            if (strcmp(e->library, library) != 0)
                continue;
            if (address)
                *address = (uint64_t)(uintptr_t)e->object;
            return 1;
        }
    }
    return 0;
}

static uint64_t g_guest_lo, g_guest_hi;
static uint64_t g_stack_lo, g_stack_hi;

void p2_hle_set_guest_range(uint64_t lo, uint64_t hi)
{
    g_guest_lo = lo;
    g_guest_hi = hi;
}

void p2_hle_guest_range(uint64_t *lo, uint64_t *hi)
{
    if (lo)
        *lo = g_guest_lo;
    if (hi)
        *hi = g_guest_hi;
}

void p2_hle_set_stack_range(uint64_t lo, uint64_t hi)
{
    g_stack_lo = lo;
    g_stack_hi = hi;
}

/* Is this host page mapped? mincore() answers without touching the page, so a
 * wrong pointer is reported instead of faulting. It is cached because the HLE
 * asks the same question about the same blocks constantly. */
static int page_is_mapped(uint64_t addr)
{
    /* Per thread: the guest runs many host threads, and a shared (page, answer)
     * pair can be written by two of them at once, leaving 
     * answer-for-another-page behind. That made a valid image address read as
     * unmapped once (2026-12-05: `sem_wait` answered EINVAL for a sem_t at
     * 0x40d28780 inside the image's own rw mapping, and the Bink thread's ud2
     * followed). */
    static __thread uint64_t last_page;
    static __thread int last_answer = -1;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        page_size = 4096;
    uint64_t page = addr & ~(uint64_t)(page_size - 1);
    if (last_answer >= 0 && page == last_page)
        return last_answer;
    unsigned char vec = 0;
    int rc = mincore((void *)(uintptr_t)page, (size_t)page_size, &vec);
    last_page = page;
    last_answer = rc == 0;
    return last_answer;
}

int p2_hle_guest_pointer(uint64_t addr, uint64_t len)
{
    if (!addr || addr < 0x10000)
        return 0; /* nothing the guest owns lives in the first 64 KiB */
    /* A range that wraps the address space is never a guest object, and the image
     * test below would accept it: `addr + len` for addr = 0xffffffffffffffff and
     * len = 1 is 0, which is "inside" any window whose top is positive, while
     * addr >= lo holds for the same all-ones value. Measured 2026-12-07: the
     * import-argument probe asked about `-1` (an NpWebApi argument), was told the
     * range was guest memory, and faulted reading it inside p2_import_call. */
    if (len > UINT64_MAX - addr)
        return 0;
    if (addr >= g_guest_lo && addr + len <= g_guest_hi)
        return 1;
    /* The stack window is not one mapping: every guest thread has its own
     * mmap'd stack inside it, with unmapped gaps between neighbours. Treating the
     * whole window as mapped made the diagnostic walk in libc.c scan into a gap
     * and fault inside strncasecmp (2026-12-05), so stack addresses go through
     * the same page check as everything else. */
    if (!page_is_mapped(addr))
        return 0;
    if (len <= 1)
        return 1;
    /* The ends are not enough: a range can start in one mapping, cross an
     * unmapped hole and end in the next (two heap blocks with a freed block
     * between them). The diagnostic walk in libc.c scanned 0x3800 bytes of a
     * guest frame, was told the range was fine, and faulted inside strncasecmp
     * on the hole — checking every page is the honest answer. */
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        page_size = 4096;
    uint64_t last = (addr + (len ? len - 1 : 0)) & ~(uint64_t)(page_size - 1);
    for (uint64_t p = (addr & ~(uint64_t)(page_size - 1)) + (uint64_t)page_size; p < last;
         p += (uint64_t)page_size)
        if (!page_is_mapped(p))
            return 0;
    return page_is_mapped(addr + (len ? len - 1 : 0));
}

int p2_hle_guest_writable(uint64_t addr, uint64_t len)
{
    if (!p2_hle_guest_pointer(addr, len))
        return 0;
    /* A range can start in one mapping and end in the next (a heap block at the
     * end of a mapping does), so both ends are checked instead of requiring one
     * mapping to contain the whole range: a mutex object at the tail of our own
     * heap was reported as "not guest memory" that way (2026-12-05). */
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return 0;
    char line[320];
    int start_ok = 0, end_ok = 0;
    uint64_t end = addr + (len ? len - 1 : 0);
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[1] != 'w')
            continue;
        if (addr >= lo && addr < hi)
            start_ok = 1;
        if (end >= lo && end < hi)
            end_ok = 1;
        if (start_ok && end_ok)
            break;
    }
    fclose(maps);
    return start_ok && end_ok;
}

unsigned p2_hle_export_count(void)
{
    unsigned n = 0;
    for (unsigned t = 0; t < P2_HLE_TABLES; t++)
        for (const p2_hle_export *e = kTables[t]; e->fn; e++)
            n++;
    return n;
}

void p2_hle_note_call(int implemented)
{
    if (implemented)
        g_implemented_calls++;
    else
        g_unimplemented_calls++;
}

void p2_hle_stats(unsigned *implemented_calls, unsigned *unimplemented_calls)
{
    if (implemented_calls)
        *implemented_calls = g_implemented_calls;
    if (unimplemented_calls)
        *unimplemented_calls = g_unimplemented_calls;
}

void p2_runtime_request_exit(int status)
{
    if (g_exit_requested)
        return;
    g_exit_requested = 1;
    g_exit_status = status;
}

int p2_runtime_exit_requested(void) { return g_exit_requested; }
int p2_runtime_exit_status(void) { return g_exit_status; }

int p2_runtime_atexit_register(void (*fn)(void *), void *arg)
{
    if (!fn)
        return 0;
    if (g_atexit_count == g_atexit_capacity) {
        unsigned want = g_atexit_capacity ? g_atexit_capacity * 2 : 256;
        void *grown = realloc(g_atexit, (size_t)want * sizeof(*g_atexit));
        if (!grown) {
            fprintf(stderr, "[hle] atexit: out of memory at %u handler(s)\n", g_atexit_count);
            return -1;
        }
        g_atexit = grown;
        g_atexit_capacity = want;
    }
    g_atexit[g_atexit_count].fn = fn;
    g_atexit[g_atexit_count].arg = arg;
    g_atexit_count++;
    return 0;
}

unsigned p2_runtime_atexit_count(void) { return g_atexit_count; }

void p2_runtime_atexit_run(void)
{
    /* Newest first, which is what both C atexit and __cxa_atexit specify. */
    while (g_atexit_count > 0) {
        g_atexit_count--;
        void (*fn)(void *) = g_atexit[g_atexit_count].fn;
        void *arg = g_atexit[g_atexit_count].arg;
        g_atexit[g_atexit_count].fn = NULL;
        g_atexit[g_atexit_count].arg = NULL;
        if (fn)
            fn(arg);
    }
}
