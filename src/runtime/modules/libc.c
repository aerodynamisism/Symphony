/* libc game-code calls.
 *
 * The game links against Sony's libc, so its C++ runtime, its allocator and its
 * string routines arrive as imports. On a PC they are the same routines: the
 * semantics are the C library's, not Sony's invention, so most of this file is a
 * thin, correct implementation over the host libc. What is not shared is the
 * heap's address space expectations, which is why every allocation goes through
 * one heap here (p2_heap_alloc) that operator new and malloc both use: a pointer
 * new returned must be valid for free() and delete, exactly as on the PS4.
 *
 * NIDs are the canonical values ps4libdoc lists for libc (see docs/MODULES.md
 * for the source of each row; the trace in docs/BOOTLOG.md is what put them
 * here).
 */
#include "boot/boot.h"
#include "runtime/modules.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>

#include <execinfo.h>
#include <locale.h>
#include <stdarg.h>
#include <uchar.h> /* char16_t: the guest's wchar_t is 16 bits */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unistd.h>
#include <wchar.h>

#define P2_HEAP_MAGIC 0x50324845u /* "P2HE" */

typedef struct {
    uint64_t size;  /* bytes the caller asked for */
    void *raw;      /* pointer malloc returned; free() needs this one */
    uint64_t site;  /* guest rip that asked for it, for the freed-block report */
    uint32_t magic;
    uint32_t epoch;
} p2_heap_hdr;

typedef char p2_heap_hdr_is_32[sizeof(p2_heap_hdr) == 32 ? 1 : -1];

/* Allocation ledger hook (defined with the other gated tables further down). */
static void alloc_tab_insert(uintptr_t block, uint64_t size, uint64_t site);
static void big_alloc_record(uintptr_t block, uint64_t size, uint64_t site);
static void big_alloc_release(uintptr_t block);
static void watch_alloc(uintptr_t block, uint64_t size, uint64_t site);
static void watch_free(uintptr_t p);

/* Freed blocks go into a small quarantine filled with this byte, and the fill is
 * checked before the block returns to glibc. A write into freed memory then lands in
 * recycled-but-still-ours bytes instead of a live tcache entry, and the report names
 * the size and the guest rip that allocated it — which is what a heap abort inside
 * `getifaddrs()` could never say (docs/BOOTLOG.md, 2026-12-05 (q)). */
#define P2_QUARANTINE 256u
#define P2_POISON 0xDD

typedef struct {
    uintptr_t block;
    size_t size;
    uint64_t site;
    void *raw;
} p2_quarantine_slot;

static p2_quarantine_slot g_quarantine[P2_QUARANTINE];
static unsigned g_quarantine_next;
static unsigned g_quarantine_writes_reported;

/* Allocation ledger (reporting only, changes no behaviour): every block this heap
 * hands out gets a monotonic id, and a release records whether the same raw address
 * had already been released without a fresh allocation taking it over. That answers
 * "one operator new, two owners" versus "glibc legally recycled the address"
 * (docs/BOOTLOG.md). */
static uint32_t g_alloc_epoch;
static struct {
    void *raw;
    uint32_t epoch;
    int released;
} g_ledger[512];
static unsigned g_ledger_next;

static void ledger_alloc(void *raw, uint32_t epoch)
{
    for (unsigned i = 0; i < 512; i++)
        if (g_ledger[i].raw == raw) {
            g_ledger[i].epoch = epoch;
            g_ledger[i].released = 0;
            return;
        }
    g_ledger[g_ledger_next].raw = raw;
    g_ledger[g_ledger_next].epoch = epoch;
    g_ledger[g_ledger_next].released = 0;
    g_ledger_next = (g_ledger_next + 1) % 512;
}

static void ledger_release(void *raw, uint32_t epoch, size_t size)
{
    for (unsigned i = 0; i < 512; i++)
        if (g_ledger[i].raw == raw) {
            if (g_ledger[i].released && g_ledger[i].epoch == epoch) {
                fprintf(stderr,
                        "[hle] release of already released block %p (%zu bytes, alloc id %u) "
                        "from guest 0x%llx: no allocation took the address in between\n",
                        raw, size, epoch, (unsigned long long)p2_guest_active_caller());
            }
            g_ledger[i].released = 1;
            return;
        }
}

static uintptr_t align_up(uintptr_t v, size_t align)
{
    return (v + (uintptr_t)align - 1) & ~(uintptr_t)(align - 1);
}

/* The heap is shared by every guest thread, so a single lock serialises it: the
 * engine now really runs worker threads (AK::IOThread, AK::BankManager), and an
 * unlocked allocator showed up as glibc's "double free detected in tcache 2"
 * (2026-12-05). Guest code keeps running in parallel; only the allocator does not. */
/* Recursive: realloc() is built on alloc() and free(), so the same thread must be
 * able to take the heap lock again (a plain mutex deadlocked the run inside
 * libc.realloc, 2026-12-05). */
static pthread_mutex_t g_heap_lock;
static pthread_once_t g_heap_once = PTHREAD_ONCE_INIT;

static void heap_lock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_heap_lock, &a);
    pthread_mutexattr_destroy(&a);
}

#define HEAP_LOCK() (pthread_once(&g_heap_once, heap_lock_init), pthread_mutex_lock(&g_heap_lock))
#define HEAP_UNLOCK() pthread_mutex_unlock(&g_heap_lock)

void *p2_heap_alloc_locked(size_t bytes, size_t align);
size_t p2_heap_size_locked(const void *p);
void p2_heap_free_locked(void *p);
void *p2_heap_realloc_locked(void *p, size_t bytes);

void *p2_heap_alloc(size_t bytes, size_t align)
{
    HEAP_LOCK();
    void *p = p2_heap_alloc_locked(bytes, align);
    HEAP_UNLOCK();
    return p;
}

size_t p2_heap_size(const void *p)
{
    HEAP_LOCK();
    size_t n = p2_heap_size_locked(p);
    HEAP_UNLOCK();
    return n;
}

void p2_heap_free(void *p)
{
    HEAP_LOCK();
    p2_heap_free_locked(p);
    HEAP_UNLOCK();
}

void *p2_heap_realloc(void *p, size_t bytes)
{
    HEAP_LOCK();
    void *q = p2_heap_realloc_locked(p, bytes);
    HEAP_UNLOCK();
    return q;
}

void *p2_heap_alloc_locked(size_t bytes, size_t align)
{
    if (align < 16)
        align = 16;
    if (align > 4096)
        align = 4096;
    size_t total = sizeof(p2_heap_hdr) + bytes + align;
    void *raw = malloc(total);
    if (!raw) {
        fprintf(stderr, "[hle] allocation of %zu bytes failed\n", bytes);
        return NULL;
    }
    uint8_t *p = (uint8_t *)align_up((uintptr_t)raw + sizeof(p2_heap_hdr), align);
    p2_heap_hdr *h = (p2_heap_hdr *)(p - sizeof(p2_heap_hdr));
    h->size = bytes;
    h->raw = raw;
    h->site = p2_guest_active_caller();
    alloc_tab_insert((uintptr_t)p, (uint64_t)h->size, h->site);
    {
        /* Fresh guest heap memory must be zeroed, as it is on the console, where a new
         * block comes from untouched pages. This title depends on it: its screen "ready"
         * message handler at 0x402ecfe0 tests an uninitialised field (`this+0x38`) with
         * `test %eax,%eax; js` and skips setting `this+0x3c = 1` when the value is
         * negative. Our own freed-block poison (0xDD, see p2_heap_free_locked) was being
         * recycled by the host allocator into a new 0x40-byte object, putting
         * 0xDDDDDDDD there, so 0x402ece70's condition B never became true and the
         * front-end screen machine stayed at state 0. `P2_ALLOC_FILL=1` keeps the old
         * distinct-fill behaviour for use-after-free investigations. */
        static int fill = -1;
        if (fill < 0) {
            const char *v = getenv("P2_ALLOC_FILL");
            fill = (v && *v && *v != '0') ? 0xCC : 0;
        }
        memset(p, fill, bytes);
    }
    watch_alloc((uintptr_t)p, (uint64_t)h->size, h->site);
    if (h->size >= 4096)
        big_alloc_record((uintptr_t)p, (uint64_t)h->size, (uint64_t)h->site);
    h->magic = P2_HEAP_MAGIC;
    h->epoch = ++g_alloc_epoch;
    ledger_alloc(raw, h->epoch);
    return p;
}

static p2_heap_hdr *header_of(const void *p)
{
    if (!p)
        return NULL;
    /* A block of this heap lives in the host's heap, never at a small address. A
     * small value is a register leftover (2026-12-04: `operator delete(0x1002)`
     * from the constructor-array walk), and reading its header would fault at
     * 0xffa instead of saying what happened. */
    if ((uintptr_t)p < (1ull << 40)) {
        static unsigned reported;
        if (reported < 8) {
            fprintf(stderr, "[hle] free/realloc of 0x%llx, which is not a heap block\n",
                    (unsigned long long)(uintptr_t)p);
            reported++;
        }
        return NULL;
    }
    p2_heap_hdr *h = (p2_heap_hdr *)((uint8_t *)p - sizeof(p2_heap_hdr));
    if (h->magic != P2_HEAP_MAGIC) {
        fprintf(stderr, "[hle] free/realloc of 0x%llx, which this heap did not allocate\n",
                (unsigned long long)(uintptr_t)p);
        return NULL;
    }
    return h;
}

size_t p2_heap_size_locked(const void *p)
{
    p2_heap_hdr *h = header_of(p);
    return h ? (size_t)h->size : 0;
}

/* Ownership rule for this heap: a block is owned by whoever it was handed to, and
 * exactly one release returns it. The earlier "release ring" that suppressed a
 * second release by address is gone: it could not tell a genuine second release
 * from an address that glibc legally recycled for a fresh allocation, so it both
 * hid the truth and refused to return blocks the current owner did receive.
 * What remains is the allocator's own integrity check in header_of(): a pointer
 * this heap never handed out (or one whose header was already returned) is
 * reported and not released, and every other release goes straight to free(). */
/* Returns a quarantined block to glibc, after checking that nothing wrote to it
 * since the release. */
/* Read-only lookup of a freed (quarantined) block that contains `p`, for the
 * harness's fault report: the guest that reads a freed object should be answered
 * with the guest that freed it, not with a guess. Never takes the heap lock: it is
 * only called from a signal handler, and the tables are read without mutation. */
/* Every free is also recorded in a small ring, so a fault that walks a freed
 * object long after the quarantine slot was recycled can still name the guest
 * instruction that freed it. Fixed cost, no allocation, never locked. */
static struct {
    uintptr_t block;
    uint64_t size;
    uint64_t site;
} g_free_ring[512];
static volatile unsigned g_free_ring_next;

/* Gated, exact answer to "who allocated it and which free released it". The 512-entry
 * ring is enough for a recent free; this table keeps every free of the run (open
 * addressing keyed by block address) so a block released long before the fault can
 * still be named by both sites. Allocated on first use, only with P2_TRIE_DBG set. */
typedef struct {
    uintptr_t block;
    uint64_t size;
    uint64_t alloc_site;
    uint64_t free_site;
} p2_freed_rec;

#define P2_FREED_CAP (1u << 19)
static p2_freed_rec *g_freed_tab;

/* Live-allocation table: what did we hand out at this address, and who asked. A
 * fault that reads an object with no constructor's vtable is answered here: either
 * the block was freed (table above) or it is still ours, handed to that guest site. */
static p2_freed_rec *g_alloc_tab;
static int g_freed_state = -1; /* -1 unprobed, 0 off, 1 on */
static size_t g_freed_used;

static int freed_tab_on(void)
{
    if (g_freed_state < 0) {
        /* Kept off P2_TRIE_DBG on purpose: allocating 32 MB of tracking tables moves the
         * host heap and changes which stop the guest reaches, so the gated trace would
         * describe a different run than the default one. Live-allocation and free
         * tracking have their own switch. */
        const char *on = getenv("P2_FREED_LOG");
        g_freed_state = (on && *on && *on != '0') ? 1 : 0;
        if (g_freed_state) {
            g_freed_tab = calloc(P2_FREED_CAP, sizeof(p2_freed_rec));
            g_alloc_tab = calloc(P2_FREED_CAP, sizeof(p2_freed_rec));
            if (!g_freed_tab || !g_alloc_tab)
                g_freed_state = 0;
        }
    }
    return g_freed_state;
}

static void freed_tab_insert(uintptr_t block, uint64_t size, uint64_t alloc_site,
                             uint64_t free_site)
{
    if (!freed_tab_on())
        return;
    if (g_freed_used >= P2_FREED_CAP - (P2_FREED_CAP / 4))
        return;
    size_t mask = P2_FREED_CAP - 1, i = (size_t)((block >> 4) & mask);
    for (size_t n = 0; n < P2_FREED_CAP; n++) {
        p2_freed_rec *r = &g_freed_tab[i];
        if (r->block == 0) {
            r->block = block;
            r->size = size;
            r->alloc_site = alloc_site;
            r->free_site = free_site;
            g_freed_used++;
            return;
        }
        i = (i + 1) & mask;
    }
}

/* Same lookup, but reports both ends of the lifetime: the guest that allocated the
 * block and the guest that freed it. */
static void alloc_tab_insert(uintptr_t block, uint64_t size, uint64_t site)
{
    if (!freed_tab_on())
        return;
    size_t mask = P2_FREED_CAP - 1, i = (size_t)((block >> 4) & mask);
    for (size_t n = 0; n < 4096; n++) {
        p2_freed_rec *r = &g_alloc_tab[i];
        if (r->block == 0 || r->block == block) {
            r->block = block;
            r->size = size;
            r->alloc_site = site;
            return;
        }
        i = (i + 1) & mask;
    }
}

int p2_heap_alloc_record(uintptr_t p, unsigned long long *size, unsigned long long *site,
                         unsigned long long *block)
{
    if (!freed_tab_on())
        return 0;
    size_t mask = P2_FREED_CAP - 1, i = (size_t)((p >> 4) & mask);
    for (size_t n = 0; n < 4096; n++) {
        const p2_freed_rec *r = &g_alloc_tab[i];
        if (r->block == 0)
            break;
        if (p >= r->block && p < r->block + r->size) {
            if (size)
                *size = r->size;
            if (site)
                *site = r->alloc_site;
            if (block)
                *block = r->block;
            return 1;
        }
        i = (i + 1) & mask;
    }
    return 0;
}

/* Targeted lifetime watch, gated by P2_WATCH_ALLOC=<hex guest rip>: every block that
 * site allocates is remembered (bounded, can never overflow), and the free that
 * releases one of them is attributed. This is the instrument that answers "who freed
 * the block behind [obj+0x88]" without a table that fills up mid-run. */
#define P2_WATCH_SLOTS 64
typedef struct {
    uintptr_t block;
    uint64_t size;
    uint64_t free_site;
    int freed;
    int used;
} p2_watch_slot;
static p2_watch_slot g_watch[P2_WATCH_SLOTS];
static uint64_t g_watch_site;
static int g_watch_state = -1;

static int watch_on(void)
{
    if (g_watch_state < 0) {
        const char *v = getenv("P2_WATCH_ALLOC");
        g_watch_state = 0;
        if (v && *v) {
            g_watch_site = strtoull(v, NULL, 16);
            g_watch_state = g_watch_site != 0;
        }
    }
    return g_watch_state;
}

extern void p2_watch_write_page(uintptr_t addr);

static void watch_alloc(uintptr_t block, uint64_t size, uint64_t site)
{
    if (!watch_on() || site != g_watch_site)
        return;
    {
        /* Optional second instrument: watch the page this site allocates into, so the
         * write log names who (if anyone) initialises the block's members. */
        static int page_site_set = -1;
        static uint64_t page_site;
        if (page_site_set < 0) {
            const char *v = getenv("P2_WATCH_PAGE_SITE");
            page_site = (v && *v) ? strtoull(v, NULL, 16) : 0;
            page_site_set = page_site != 0;
        }
        if (page_site_set && site == page_site)
            p2_watch_write_page(block);
    }
    for (int i = 0; i < P2_WATCH_SLOTS; i++) {
        if (!g_watch[i].used) {
            g_watch[i].used = 1;
            g_watch[i].block = block;
            g_watch[i].size = size;
            g_watch[i].freed = 0;
            g_watch[i].free_site = 0;
            return;
        }
    }
}

static void watch_free(uintptr_t p)
{
    if (!watch_on())
        return;
    for (int i = 0; i < P2_WATCH_SLOTS; i++) {
        if (g_watch[i].used && p >= g_watch[i].block && p < g_watch[i].block + g_watch[i].size) {
            g_watch[i].freed++;
            g_watch[i].free_site = p2_guest_active_caller();
        }
    }
}

/* How many times, and by which guest, a watched block (or something inside it) was
 * released. 0 means the block is still allocated. */
int p2_heap_watch_report(uintptr_t p, unsigned *frees, unsigned long long *free_site)
{
    if (!watch_on())
        return 0;
    for (int i = 0; i < P2_WATCH_SLOTS; i++) {
        if (g_watch[i].used && p >= g_watch[i].block && p < g_watch[i].block + g_watch[i].size) {
            if (frees)
                *frees = (unsigned)g_watch[i].freed;
            if (free_site)
                *free_site = g_watch[i].free_site;
            return 1;
        }
    }
    return 0;
}

int p2_heap_freed_record(uintptr_t p, unsigned long long *size, unsigned long long *alloc_site,
                         unsigned long long *free_site, unsigned long long *block)
{
    if (freed_tab_on()) {
        size_t mask = P2_FREED_CAP - 1, i = (size_t)((p >> 4) & mask);
        for (size_t n = 0; n < 8192; n++) {
            const p2_freed_rec *r = &g_freed_tab[i];
            if (r->block == 0)
                break;
            if (p >= r->block && p < r->block + r->size) {
                if (size)
                    *size = r->size;
                if (alloc_site)
                    *alloc_site = r->alloc_site;
                if (free_site)
                    *free_site = r->free_site;
                if (block)
                    *block = r->block;
                return 1;
            }
            i = (i + 1) & mask;
        }
    }
    return 0;
}

int p2_heap_freed_describe(uintptr_t p, unsigned long long *size, unsigned long long *site,
                           unsigned long long *block)
{
    if (freed_tab_on()) {
        size_t mask = P2_FREED_CAP - 1, i = (size_t)((p >> 4) & mask);
        for (size_t n = 0; n < 8192; n++) {
            const p2_freed_rec *r = &g_freed_tab[i];
            if (r->block == 0)
                break;
            if (p >= r->block && p < r->block + r->size) {
                if (size)
                    *size = r->size;
                if (site)
                    *site = r->free_site;
                if (block)
                    *block = r->block;
                return 1;
            }
            i = (i + 1) & mask;
        }
    }
    for (unsigned i = 0; i < 512; i++) {
        unsigned k = (g_free_ring_next + 512 - 1 - i) % 512;
        uintptr_t b = g_free_ring[k].block;
        uint64_t n = g_free_ring[k].size;
        if (!b || !n)
            continue;
        if (p >= b && p < b + n) {
            if (size)
                *size = n;
            if (site)
                *site = g_free_ring[k].site;
            if (block)
                *block = b;
            return 1;
        }
    }
    for (unsigned i = 0; i < P2_QUARANTINE; i++) {
        const p2_quarantine_slot *s = &g_quarantine[i];
        if (!s->block || !s->size)
            continue;
        if (p >= s->block && p < s->block + s->size) {
            if (size)
                *size = (unsigned long long)s->size;
            if (site)
                *site = (unsigned long long)s->site;
            if (block)
                *block = (unsigned long long)s->block;
            return 1;
        }
    }
    return 0;
}

static void quarantine_release(p2_quarantine_slot *slot)
{
    if (!slot->raw)
        return;
    const uint8_t *bytes = (const uint8_t *)slot->block;
    size_t probe = slot->size < 32 ? slot->size : 32;
    size_t written = 0;
    for (size_t i = 0; i < probe; i++)
        if (bytes[i] != P2_POISON)
            written++;
    for (size_t i = 0; i < probe; i++)
        if (bytes[slot->size - 1 - i] != P2_POISON)
            written++;
    if (written && g_quarantine_writes_reported < 8) {
        g_quarantine_writes_reported++;
        fprintf(stderr,
                "[hle] heap block of %zu byte(s) at 0x%llx, allocated from guest 0x%llx, was "
                "written after it was freed (%zu poisoned byte(s) changed)\n",
                slot->size, (unsigned long long)slot->block, (unsigned long long)slot->site, written);
    }
    /* The raw block goes back to the host allocator on the next line, and the host
     * allocator hands recycled bytes straight back to a later guest allocation. Clear the
     * debug poison first so it can never appear inside guest-visible memory. */
    if (slot->size)
        memset((void *)(uintptr_t)slot->block, 0, slot->size);
    free(slot->raw);
    memset(slot, 0, sizeof(*slot));
}

void p2_heap_free_locked(void *p)
{
    p2_heap_hdr *h = header_of(p);
    if (!h)
        return;
    void *raw = h->raw;
    size_t size = (size_t)h->size;
    uint64_t site = h->site;
    ledger_release(raw, h->epoch, size);
    h->magic = 0;
    /* Poison and hold: a later write is then visible as changed poison, and the
     * block's bytes cannot break a live glibc bin in the meantime. */
    big_alloc_release((uintptr_t)p);
    if (size && size <= (size_t)(16u << 20)) {
        watch_free((uintptr_t)p);
        freed_tab_insert((uintptr_t)p, (uint64_t)size, site,
                         (uint64_t)p2_guest_active_caller());
        unsigned slot_i = g_free_ring_next++ % 512;
        g_free_ring[slot_i].block = (uintptr_t)p;
        g_free_ring[slot_i].size = size;
        g_free_ring[slot_i].site = site;
        memset(p, P2_POISON, size);
        p2_quarantine_slot *slot = &g_quarantine[g_quarantine_next];
        quarantine_release(slot);
        slot->block = (uintptr_t)p;
        slot->size = size;
        slot->site = site;
        slot->raw = raw;
        g_quarantine_next = (g_quarantine_next + 1) % P2_QUARANTINE;
        return;
    }
    free(raw);
}


void *p2_heap_realloc_locked(void *p, size_t bytes)
{
    if (!p)
        return p2_heap_alloc(bytes, 16);
    if (bytes == 0) {
        p2_heap_free(p);
        return NULL;
    }
    p2_heap_hdr *h = header_of(p);
    if (!h)
        return NULL;
    size_t old = (size_t)h->size;
    void *fresh = p2_heap_alloc(bytes, 16);
    if (!fresh)
        return NULL;
    memcpy(fresh, p, old < bytes ? old : bytes);
    p2_heap_free(p);
    return fresh;
}

/* ---- GPU address resolution -------------------------------------------- *
 *
 * The guest hands the GPU 32-bit addresses; it builds them by truncating the CPU
 * pointer it stores (measured: sceGnmSubmitAndFlipCommandBuffers submits
 * 0xa3dffe98 while the buffer it wrote lives at 0x7f..__a3dffe98). On a real PS4
 * every user pointer is below 4 GiB, so that truncation is lossless there and is
 * how the engine's GPU addresses are formed. Our host heap is not below 4 GiB, so
 * a submitted address can only be resolved by finding the block whose low 32 bits
 * it names. Blocks of 4 KiB and up are recorded here for exactly that lookup; it is
 * the pointer arithmetic the guest already did, not a heuristic about the GPU.
 */
#define P2_BIG_ALLOC_CAP 2048u

typedef struct {
    uintptr_t block;
    uint64_t size;
    uint64_t site; /* the guest instruction that asked for the block */
    int freed;
} p2_big_alloc;

static p2_big_alloc g_big_alloc[P2_BIG_ALLOC_CAP];
static unsigned g_big_next;

static void big_alloc_record(uintptr_t block, uint64_t size, uint64_t site)
{
    p2_big_alloc *slot = &g_big_alloc[g_big_next++ % P2_BIG_ALLOC_CAP];
    slot->block = block;
    slot->size = size;
    slot->site = site;
    slot->freed = 0;
}

/* A release marks the ring entry, so a word that names a block is answered "freed" rather than
 * read as though the bytes were still the guest's. The ring only holds the most recent
 * P2_BIG_ALLOC_CAP allocations, so an entry that has been recycled is gone, not stale. */
static void big_alloc_release(uintptr_t block)
{
    for (unsigned i = 0; i < P2_BIG_ALLOC_CAP; i++)
        if (g_big_alloc[i].block == block)
            g_big_alloc[i].freed = 1;
}

/* Resolves a 32-bit GPU address to the guest bytes it names: the block whose low 32
 * bits, added to the offset inside it, give the submitted address. Returns NULL when
 * no live block of this heap covers the range. */
void *p2_heap_resolve_gpu(uint64_t gpu_addr, uint64_t len)
{
    if (!len || gpu_addr > 0xFFFFFFFFull)
        return NULL;
    for (unsigned i = 0; i < P2_BIG_ALLOC_CAP; i++) {
        uintptr_t block = g_big_alloc[i].block;
        if (!block)
            continue;
        uint64_t low = (uint64_t)block & 0xFFFFFFFFull;
        if (gpu_addr < low || gpu_addr - low + len > g_big_alloc[i].size)
            continue;
        return (void *)(block + (uintptr_t)(gpu_addr - low));
    }
    return NULL;
}

/* Every block of this heap that can produce one GPU word, for the write watch's provider report:
 * the guest word is a truncation of the host pointer, so a block produces it when the word is at
 * or above the block's low 32 bits and the rest of the requested range still fits inside the
 * block. Unlike p2_heap_resolve_gpu this does not stop at the first match and does not skip a
 * released block: the caller is told the base, end, size, guest word, allocation site and
 * whether the block was released, so an ambiguity is stated rather than resolved silently.
 * Read-only, never allocates, safe to call from the watch path. */
int p2_heap_candidates_gpu(uint64_t gpu_addr, uint64_t len, uint64_t *hosts, uint64_t *sizes,
                           uint32_t *words, uint64_t *sites, int *freed, int cap)
{
    int n = 0;
    if (gpu_addr > 0xFFFFFFFFull)
        return 0;
    for (unsigned i = 0; i < P2_BIG_ALLOC_CAP && n < cap; i++) {
        uintptr_t block = g_big_alloc[i].block;
        if (!block)
            continue;
        uint64_t low = (uint64_t)block & 0xFFFFFFFFull;
        if (gpu_addr < low)
            continue;
        uint64_t off = gpu_addr - low;
        if (off >= g_big_alloc[i].size || len > g_big_alloc[i].size - off)
            continue;
        if (hosts)
            hosts[n] = (uint64_t)block;
        if (sizes)
            sizes[n] = g_big_alloc[i].size;
        if (words)
            words[n] = (uint32_t)low;
        if (sites)
            sites[n] = g_big_alloc[i].site;
        if (freed)
            freed[n] = g_big_alloc[i].freed;
        n++;
    }
    return n;
}

/* ---- malloc family ------------------------------------------------------ */

static uint64_t h_malloc(uint64_t size, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)p2_heap_alloc((size_t)size, 16);
}

static uint64_t h_calloc(uint64_t n, uint64_t size, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    uint64_t total = n * size;
    void *p = p2_heap_alloc((size_t)total, 16);
    if (p)
        memset(p, 0, (size_t)total);
    return (uint64_t)(uintptr_t)p;
}

static uint64_t h_realloc(uint64_t p, uint64_t size, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)p2_heap_realloc((void *)(uintptr_t)p, (size_t)size);
}

static uint64_t h_free(uint64_t p, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_heap_free((void *)(uintptr_t)p);
    return 0;
}

static uint64_t h_memalign(uint64_t align, uint64_t size, uint64_t c, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)p2_heap_alloc((size_t)size, (size_t)align);
}

static uint64_t h_posix_memalign(uint64_t out, uint64_t align, uint64_t size, uint64_t d,
                                 uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    void *p = p2_heap_alloc((size_t)size, (size_t)align);
    if (!p)
        return 12; /* ENOMEM */
    *(void **)(uintptr_t)out = p;
    return 0;
}

static uint64_t h_aligned_alloc(uint64_t align, uint64_t size, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)p2_heap_alloc((size_t)size, (size_t)align);
}

static uint64_t h_usable_size(uint64_t p, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)p2_heap_size((const void *)(uintptr_t)p);
}

/* ---- C++ operator new / delete ------------------------------------------ */

/* The app driver's producer (guest 0x40300e80) builds the object whose byte +0x19 is the poster
 * gate by `operator new(0x228)` from 0x40300eb3 and stores it at [this+0x180]. Recording that
 * allocation here is how the runtime can read the poster the guest itself writes, without patching
 * guest code or guessing the object's address. */
static uintptr_t g_producer_object;

uintptr_t p2_probe_producer_object(void)
{
    return g_producer_object;
}

static uint64_t h_new(uint64_t size, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    void *p = p2_heap_alloc((size_t)size, 16);
    if (!p)
        fprintf(stderr, "[hle] operator new(%llu) failed\n", (unsigned long long)size);
    extern uint64_t p2_guest_active_caller(void);
    if (size == 0x228ull)
        fprintf(stderr, "[probe] operator new(0x228) from 0x%llx\n",
                (unsigned long long)p2_guest_active_caller());
    /* The make-screen edge: 0x402fa700 (primary vtable slot +0x58) clears the poster's +0x19 at
     * 0x402fa70a and then allocates the 0x40-byte screen object at 0x402fa724. Recording that
     * allocation is the only runtime proof available that the edge ran at all. */
    if (size == 0x40ull && p2_guest_active_caller() == 0x402fa724ull)
        fprintf(stderr, "[probe] make-screen 0x402fa700 ran: operator new(0x40) from 0x402fa724\n");
    /* The guest's code is mapped at a base the runtime chooses, so the caller of this allocation
     * arrives as "guest virtual address - base"; the producer's return address 0x40300eb3 shows up
     * as 0x300eb3. Match on the low 24 bits, which is the offset inside the guest's text. */
    if (size == 0x228ull && (p2_guest_active_caller() & 0xffffffull) == 0x300eb3ull) {
        g_producer_object = (uintptr_t)p;
        fprintf(stderr, "[probe] the producer allocated its poster object at 0x%llx (0x228 bytes)\n",
                (unsigned long long)g_producer_object);
    }
    return (uint64_t)(uintptr_t)p;
}

static uint64_t h_delete(uint64_t p, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_heap_free((void *)(uintptr_t)p);
    return 0;
}

/* ---- string and memory routines ----------------------------------------- */

#define P2_THIN6(name, expr)                                                                       \
    static uint64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,          \
                         uint64_t a6)                                                               \
    {                                                                                              \
        (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;                                          \
        return (expr);                                                                             \
    }

P2_THIN6(h_memcpy, (uint64_t)(uintptr_t)memcpy((void *)(uintptr_t)a1, (const void *)(uintptr_t)a2,
                                               (size_t)a3))
P2_THIN6(h_memmove, (uint64_t)(uintptr_t)memmove((void *)(uintptr_t)a1, (const void *)(uintptr_t)a2,
                                                 (size_t)a3))
P2_THIN6(h_memset, (uint64_t)(uintptr_t)memset((void *)(uintptr_t)a1, (int)a2, (size_t)a3))
P2_THIN6(h_memcmp, (uint64_t)(int64_t)memcmp((const void *)(uintptr_t)a1,
                                             (const void *)(uintptr_t)a2, (size_t)a3))
P2_THIN6(h_memchr, (uint64_t)(uintptr_t)memchr((const void *)(uintptr_t)a1, (int)a2, (size_t)a3))
P2_THIN6(h_strlen, (uint64_t)strlen((const char *)(uintptr_t)a1))
P2_THIN6(h_strnlen, (uint64_t)strnlen((const char *)(uintptr_t)a1, (size_t)a2))
P2_THIN6(h_strcpy, (uint64_t)(uintptr_t)strcpy((char *)(uintptr_t)a1, (const char *)(uintptr_t)a2))
P2_THIN6(h_strncpy, (uint64_t)(uintptr_t)strncpy((char *)(uintptr_t)a1, (const char *)(uintptr_t)a2,
                                                 (size_t)a3))
P2_THIN6(h_strcmp, (uint64_t)(int64_t)strcmp((const char *)(uintptr_t)a1,
                                             (const char *)(uintptr_t)a2))
P2_THIN6(h_strncmp, (uint64_t)(int64_t)strncmp((const char *)(uintptr_t)a1,
                                               (const char *)(uintptr_t)a2, (size_t)a3))
P2_THIN6(h_strchr, (uint64_t)(uintptr_t)strchr((const char *)(uintptr_t)a1, (int)a2))
P2_THIN6(h_strrchr, (uint64_t)(uintptr_t)strrchr((const char *)(uintptr_t)a1, (int)a2))
P2_THIN6(h_strstr, (uint64_t)(uintptr_t)strstr((const char *)(uintptr_t)a1,
                                               (const char *)(uintptr_t)a2))
/* strtok(char *s, const char *delim) -> char*, libc NID 0xA15919F16F3F43C0.
 *
 * Named from the guest's own use, not guessed: the parse loop at 0x47c4a1..0x47c559 calls
 * it as (buffer, ", \r\n\t") and then as (NULL, ", \r\n\t") until it returns NULL, which
 * is strtok's continuation contract exactly. It was answered 0, so that loop's body never
 * ran and the list it builds came out empty. The cursor is per thread for the same reason
 * glibc's is: the engine tokenizes from more than one thread. */
static __thread char *g_strtok_cursor;
static uint64_t h_strtok(uint64_t s, uint64_t delim, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    const char *dl = (const char *)(uintptr_t)delim;
    char *p = s ? (char *)(uintptr_t)s : g_strtok_cursor;
    if (!p || !dl)
        return 0;
    p += strspn(p, dl);
    if (*p == '\0') {
        g_strtok_cursor = NULL;
        return 0;
    }
    char *tok = p;
    p += strcspn(p, dl);
    if (*p) {
        *p = '\0';
        g_strtok_cursor = p + 1;
    } else {
        g_strtok_cursor = NULL;
    }
    return (uint64_t)(uintptr_t)tok;
}

static uint64_t h_strdup(uint64_t s, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    const char *str = (const char *)(uintptr_t)s;
    size_t n = strlen(str) + 1;
    void *p = p2_heap_alloc(n, 16);
    if (p)
        memcpy(p, str, n);
    return (uint64_t)(uintptr_t)p;
}

/* libc exposes its case tables so libstdc++'s ctype facets can index them
 * directly. One entry per character, **16 bits wide**: every measured caller
 * scales the index by two before loading a byte or a halfword from it, so a byte
 * table made every fold read a neighbour's value.
 *
 *   guest 0x3fe239  mov (%rax,%rcx,2),%al    low byte of entry c
 *   guest 0x373584  mov (%rax,%r12,2),%al    low byte of entry c
 *   guest 0x405e3169 movzwl (%rax,%r12,2),%ecx   the archive name-trie walk
 *
 * The archive lookup is what proved it: the RSB name trie compares the folded
 * query character with each node's low byte, so with a byte table no archive name
 * could ever be found and the engine fell back to loose files (docs/BOOTLOG.md).
 * The mapping is the "C" locale: ASCII letters folded, every other value
 * unchanged, in the low byte of each 16-bit entry. */
static unsigned short g_upper[256];
static unsigned short g_lower[256];
static int g_case_tables_ready;

static void build_case_tables(void)
{
    for (int i = 0; i < 256; i++) {
        unsigned char c = (unsigned char)i;
        if (c >= 'a' && c <= 'z')
            g_upper[i] = (unsigned short)(c - 'a' + 'A');
        else
            g_upper[i] = (unsigned short)c;
        if (c >= 'A' && c <= 'Z')
            g_lower[i] = (unsigned short)(c - 'A' + 'a');
        else
            g_lower[i] = (unsigned short)c;
    }
    g_case_tables_ready = 1;
}

/* P2_TRIE_DBG=1 traces the archive name-trie lookup (guest 0x405e3140), which
 * calls _Getptoupper once per comparison. It prints where the walk starts, the
 * name the engine asks for, and - once per ten comparisons - how far the walk
 * got, so a lookup that stops early can be told apart from one that completes.
 * Silent and unmeasured unless the variable is set. */
static void trie_probe(uint64_t caller)
{
    static int enabled = -1;
    static int calls;
    if (enabled < 0) {
        const char *e = getenv("P2_TRIE_DBG");
        enabled = e && *e && *e != '0';
    }
    if (!enabled || caller != 0x5e3169ull)
        return;
    calls++;

    if (calls <= 2 || calls % 10 == 0) {
        /* The mounted index: 0x40d1d5a8 holds the ResStreamsManager, +0x8f0 the
         * index object, whose name view (this walk's argument) sits at +0x30. */
        uint64_t rsm = 0, holder = 0, header = 0, base = 0, table = 0;
        unsigned units = 0;
        if (p2_hle_guest_pointer(0x40d1d5a8ull, 8))
            rsm = *(const uint64_t *)(uintptr_t)0x40d1d5a8ull;
        if (rsm && p2_hle_guest_pointer(rsm + 0x8f0, 0x40)) {
            holder = *(const uint64_t *)(uintptr_t)(rsm + 0x8f0);
            if (holder && p2_hle_guest_pointer(holder + 0x20, 0x20)) {
                header = *(const uint64_t *)(uintptr_t)(holder + 0x20);
                base = *(const uint64_t *)(uintptr_t)(holder + 0x30);
                units = *(const unsigned *)(uintptr_t)(holder + 0x38);
                table = *(const uint64_t *)(uintptr_t)(holder + 0x78);
            }
        }
        unsigned pool[2] = {0}, hdr[3] = {0};
        if (base && p2_hle_guest_pointer(base, sizeof pool))
            memcpy(pool, (const void *)(uintptr_t)base, sizeof pool);
        if (header && p2_hle_guest_pointer(header, 0x80)) {
            hdr[0] = *(const unsigned *)(uintptr_t)(header + 0x10);
            hdr[1] = *(const unsigned *)(uintptr_t)(header + 0x14);
            hdr[2] = *(const unsigned *)(uintptr_t)(header + 0x6c);
        }

        /* The name the engine asked for lives in the frame of whoever called the
         * walk; its frame pointer is the walk's saved one. */
        uint64_t walk_rbp = p2_guest_last_rbp(), caller_rbp = 0;
        if (walk_rbp && p2_hle_guest_pointer(walk_rbp, 8))
            caller_rbp = *(const uint64_t *)(uintptr_t)walk_rbp;
        /* The query string this comparison is for sits in the caller's frame,
         * but reading another mapping from here is racy: the guest can free or
         * remap that block between the mapped-page check and the read, which is
         * exactly how this diagnostic faulted five times (2026-12-05, inside
         * memcpy and inside strncasecmp). The probe therefore reports only state
         * that cannot move under it; the field is kept so the log format does not
         * change. */
        char query[64] = "";
        (void)caller_rbp;

        fprintf(stderr,
                "[trie] comparison %d: view 0x%llx base 0x%llx units 0x%x (header 0x%llx "
                "f10 0x%x f14 0x%x f6c 0x%x) trie root 0x%08x, query \"%s\"\n",
                calls, (unsigned long long)(holder + 0x30), (unsigned long long)base, units,
                (unsigned long long)header, hdr[0], hdr[1], hdr[2], pool[0], query);

        /* The group stage. The parsed header in memory, the 200-byte group record
         * 492, and the 152-byte header entry the engine built that record from,
         * so the runtime record can be compared field by field with the archive. */
        if (header && p2_hle_guest_pointer(header, 0x70) &&
            p2_hle_guest_pointer(table + 492ull * 200ull, 200)) {
            const unsigned *h = (const unsigned *)(uintptr_t)header;
            const unsigned char *r = (const unsigned char *)(uintptr_t)(table + 492ull * 200ull);
            fprintf(stderr,
                    "[trie] header f28 0x%x f2c 0x%x f30 0x%x f48 0x%x f4c 0x%x f50 0x%x "
                    "f60 0x%x f64 0x%x f68 0x%x\n",
                    h[0x28 / 4], h[0x2c / 4], h[0x30 / 4], h[0x48 / 4], h[0x4c / 4],
                    h[0x50 / 4], h[0x60 / 4], h[0x64 / 4], h[0x68 / 4]);
            char name[48] = "";
            memcpy(name, r + 8, 32);
            name[32] = 0;
            fprintf(stderr,
                    "[trie] record[492] name \"%s\" +30 0x%llx units 0x%x +40 0x%x +48 0x%llx "
                    "+50 0x%x +54 0x%x +58 0x%llx +90 0x%x +98 0x%llx +a0 0x%x\n",
                    name,
                    (unsigned long long)*(const uint64_t *)(const void *)(r + 0x30),
                    *(const unsigned *)(const void *)(r + 0x38),
                    *(const unsigned *)(const void *)(r + 0x40),
                    (unsigned long long)*(const uint64_t *)(const void *)(r + 0x48),
                    *(const unsigned *)(const void *)(r + 0x50),
                    *(const unsigned *)(const void *)(r + 0x54),
                    (unsigned long long)*(const uint64_t *)(const void *)(r + 0x58),
                    *(const unsigned *)(const void *)(r + 0x90),
                    (unsigned long long)*(const uint64_t *)(const void *)(r + 0x98),
                    *(const unsigned *)(const void *)(r + 0xa0));
            /* The header entry the mount parse read for group 492. */
            uint64_t e = (uint64_t)header + h[0x2c / 4] + 492ull * h[0x30 / 4];
            if (p2_hle_guest_pointer(e, 0xcc)) {
                const unsigned char *b = (const unsigned char *)(uintptr_t)e;
                unsigned f80 = *(const unsigned *)(const void *)(b + 0x80);
                unsigned f84 = *(const unsigned *)(const void *)(b + 0x84);
                unsigned f88 = *(const unsigned *)(const void *)(b + 0x88);
                unsigned fc4 = *(const unsigned *)(const void *)(b + 0xc4);
                char ename[48] = "";
                memcpy(ename, b, 32);
                ename[32] = 0;
                fprintf(stderr,
                        "[trie] header entry 492 @0x%llx name \"%s\" f80 0x%x f84 0x%x "
                        "f88 0x%x fc4 0x%x\n",
                        (unsigned long long)e, ename, f80, f84, f88, fc4);
            }
        }
    }
}

/* `P2_CTYPE_SITES=1`: every distinct guest code site that asks for a case or class table, once.
 * A text engine that decides a character's size or glyph by a case test calls one of these, so the
 * site names the layout code without having to guess its address. */
static void ctype_site_probe(const char *which, uint64_t caller)
{
    static int on = -1;
    static uint64_t seen[64];
    static unsigned nseen;
    if (on < 0)
        on = getenv("P2_CTYPE_SITES") != NULL;
    if (!on)
        return;
    for (unsigned i = 0; i < nseen; i++)
        if (seen[i] == caller)
            return;
    if (nseen < 64u) {
        seen[nseen++] = caller;
        fprintf(stderr, "[ctype] %s asked from guest 0x%llx (site %u)\n", which,
                (unsigned long long)caller, nseen);
    }
}

static uint64_t h_getptoupper(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!g_case_tables_ready)
        build_case_tables();
    ctype_site_probe("_Getptoupper", p2_guest_active_caller());
    trie_probe(p2_guest_active_caller());
    return (uint64_t)(uintptr_t)g_upper;
}

static uint64_t h_getptolower(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!g_case_tables_ready)
        build_case_tables();
    return (uint64_t)(uintptr_t)g_lower;
}

/* _Getpctype() returns the current locale's character-classification table: one
 * unsigned short per character, indexed by the byte value, with the entry at
 * index -1 reserved for EOF (callers pass a sign-extended byte), so the pointer
 * handed out points at element 1 of a 257-entry array. The guest stores this
 * pointer in a std::ctype facet and reads it later, so a 0 answer becomes a
 * wild read instead of a wrong classification.
 *
 * The bit values are the BSD ones (`_U 0x1, _L 0x2, _N 0x4, _S 0x8, _P 0x10,
 * _C 0x20, _X 0x40, _B 0x80`), which is what Sony's BSD-derived libc headers
 * define and what libstdc++ was compiled against. This runtime has not verified
 * each bit against guest code yet: docs/MODULES.md records _Getpctype as
 * partial for that reason. */
#define P2_CT_U 0x01u
#define P2_CT_L 0x02u
#define P2_CT_N 0x04u
#define P2_CT_S 0x08u
#define P2_CT_P 0x10u
#define P2_CT_C 0x20u
#define P2_CT_X 0x40u
#define P2_CT_B 0x80u

static unsigned short g_ctype[257]; /* element 0 stands for EOF */
static int g_ctype_ready;

static void build_ctype_table(void)
{
    for (int i = 0; i < 256; i++) {
        unsigned char c = (unsigned char)i;
        unsigned short mask = 0;
        if (c >= 'A' && c <= 'Z')
            mask |= P2_CT_U;
        if (c >= 'a' && c <= 'z')
            mask |= P2_CT_L;
        if (c >= '0' && c <= '9')
            mask |= P2_CT_N;
        if (c == ' ' || (c >= '\t' && c <= '\r'))
            mask |= P2_CT_S;
        if (c < 0x20 || c == 0x7f)
            mask |= P2_CT_C;
        int alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (c >= 0x20 && c <= 0x7e && !alnum && !(mask & P2_CT_S))
            mask |= P2_CT_P;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
            mask |= P2_CT_X;
        if (c == ' ' || c == '\t')
            mask |= P2_CT_B;
        g_ctype[i + 1] = mask;
    }
    g_ctype[0] = 0; /* EOF classifies as nothing */
    g_ctype_ready = 1;
}

/* The table `_Getpctype()` hands to libstdc++, which is a *different numbering*
 * from the one `_Iswctype`'s descriptor uses above, and it is not ours to pick.
 * The guest's own class masks are the authority: `_Names` (export symbol 703 of
 * libc.prx, served below) carries alnum `0x232`, alpha `0x212`, upper `0x002`,
 * lower `0x010`, digit `0x020`, punct `0x008`, xdigit `0x001`, cntrl `0x080`,
 * space `0x144`, blank `0x544`, graph `0x23a`, print `0x23f`. alnum is exactly
 * alpha|digit only with those bits, graph is alnum|punct, and print is graph
 * plus `0x5`, so the space atoms are `0x100|0x040|0x004` plus `0x400` for blank.
 *
 * Measured use, which is why this matters: guest 0x782c3e stores the pointer in a
 * `std::ctype<wchar_t>` facet (`facet+0x10`), and that facet's `do_is` at
 * 0x78266a..0x782673 is `test mask, (table + narrow(c) * 2)` — a 16-bit
 * intersection. With the BSD bits above, a backslash's `0x10` met the engine's
 * alnum mask `0x232`, so `regex_traits::is(alnum, L'\\')` said true and the
 * scanner's escape validator (guest 0x82bed0) refused a doubled backslash with
 * `error_escape(2)` (docs/BOOTLOG.md). */
#define P2_GT_XDIGIT 0x001u
#define P2_GT_UPPER 0x002u
#define P2_GT_PRSPACE 0x004u
#define P2_GT_PUNCT 0x008u
#define P2_GT_LOWER 0x010u
#define P2_GT_DIGIT 0x020u
#define P2_GT_WHITE 0x040u
#define P2_GT_CNTRL 0x080u
#define P2_GT_SPACE 0x100u
#define P2_GT_ALPHA 0x200u
#define P2_GT_BLANK 0x400u

static unsigned short g_ctype_std[257]; /* element 0 stands for EOF */
static int g_ctype_std_ready;

static void build_ctype_std_table(void)
{
    for (int i = 0; i < 256; i++) {
        unsigned char c = (unsigned char)i;
        unsigned short mask = 0;
        int upper = c >= 'A' && c <= 'Z';
        int lower = c >= 'a' && c <= 'z';
        int digit = c >= '0' && c <= '9';
        int white = c == ' ' || (c >= '\t' && c <= '\r');
        if (upper)
            mask |= P2_GT_UPPER | P2_GT_ALPHA;
        if (lower)
            mask |= P2_GT_LOWER | P2_GT_ALPHA;
        if (digit)
            mask |= P2_GT_DIGIT;
        if ((digit) || (upper && c <= 'F') || (lower && c <= 'f'))
            mask |= P2_GT_XDIGIT;
        if (white)
            mask |= P2_GT_SPACE | P2_GT_WHITE;
        if (c == ' ' || c == '\t') /* blank: space and tab only */
            mask |= P2_GT_BLANK | P2_GT_PRSPACE;
        if (c < 0x20 || c == 0x7f)
            mask |= P2_GT_CNTRL;
        int alnum = upper || lower || digit;
        if (c >= 0x20 && c <= 0x7e && !alnum && !white && c != ' ')
            mask |= P2_GT_PUNCT;
        g_ctype_std[i + 1] = mask;
    }
    g_ctype_std[0] = 0; /* EOF classifies as nothing */
    g_ctype_std_ready = 1;
}

static uint64_t h_getpctype(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!g_ctype_std_ready)
        build_ctype_std_table();
    ctype_site_probe("_Getpctype", p2_guest_active_caller());
    return (uint64_t)(uintptr_t)&g_ctype_std[1];
}

/* wmemcpy(dst, src, n) with two-byte wchar_t, as measured above. */
static uint64_t h_wmemcpy(uint64_t dst, uint64_t src, uint64_t count, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (dst && src && count)
        memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, (size_t)count * 2u);
    return dst;
}

/* ---- process lifetime --------------------------------------------------- */

static uint64_t h_init_env(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                           uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* _init_env() is libc's runtime initialiser; on the PS4 it points the libc
     * at its process parameters. The HLE has no such structure, and the game
     * only checks that the call returns, so 0 is the whole contract. */
    return 0;
}

static uint64_t h_atexit(uint64_t fn, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(int64_t)p2_runtime_atexit_register((void (*)(void *))(uintptr_t)fn, NULL);
}

static uint64_t h_cxa_atexit(uint64_t fn, uint64_t arg, uint64_t dso, uint64_t d, uint64_t e,
                             uint64_t f)
{
    (void)dso; (void)d; (void)e; (void)f;
    return (uint64_t)(int64_t)p2_runtime_atexit_register((void (*)(void *))(uintptr_t)fn,
                                                         (void *)(uintptr_t)arg);
}

/* Static local initialisation guards ("magic statics"). The guard object is
 * eight zero-initialised bytes next to the local; acquire returns non-zero when
 * the initialiser must run, release marks it done. The boot runs its
 * constructors on one thread, so the byte compare is enough here; a second guest
 * thread entering a static initialiser would need a real lock, and that is
 * recorded as a limitation in docs/MODULES.md rather than pretended away. */
/* A guard whose address is not a guest pointer is a call the guest never made:
 * the constructor-array walk of this build calls import stubs with no arguments
 * (2026-12-04 run: `__cxa_guard_release(0x1002, 0x20800000)`, the register
 * leftovers of the previous import), and dereferencing 0x1002 faults in the HLE
 * rather than in the guest. Report it and answer as if the guard were clear, so
 * the run continues and the trace says why. */
static int guard_ok(uint64_t guard, const char *who)
{
    if (p2_hle_guest_pointer(guard, 1))
        return 1;
    static unsigned reported;
    if (reported < 8) {
        fprintf(stderr, "[hle] %s(0x%llx): not a guest address, ignored\n", who,
                (unsigned long long)guard);
        reported++;
    }
    return 0;
}

static uint64_t h_guard_acquire(uint64_t guard, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!guard)
        return 1;
    if (!guard_ok(guard, "__cxa_guard_acquire"))
        return 1;
    return *(volatile uint8_t *)(uintptr_t)guard == 0 ? 1 : 0;
}

static uint64_t h_guard_release(uint64_t guard, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (guard && guard_ok(guard, "__cxa_guard_release"))
        *(volatile uint8_t *)(uintptr_t)guard = 1;
    return 0;
}

static uint64_t h_guard_abort(uint64_t guard, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)guard; (void)b; (void)c; (void)d; (void)e; (void)f;
    /* The initialiser threw; the guard stays clear so a later call retries. */
    return 0;
}

static uint64_t h_pure_virtual(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                               uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    fprintf(stderr, "[hle] the guest called a pure virtual function\n");
    p2_runtime_request_exit(134);
    return 0;
}

static uint64_t h_cxa_finalize(uint64_t dso, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)dso; (void)b; (void)c; (void)d; (void)e; (void)f;
    /* The object is dlclose'd at process exit on the PS4; the harness runs the
     * handlers then (p2_runtime_atexit_run). Nothing to do in the middle of a
     * boot, and running them early would be worse than not running them. */
    return 0;
}

static uint64_t h_exit(uint64_t status, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_runtime_atexit_run();
    p2_runtime_request_exit((int)status);
    return 0;
}

static uint64_t h_abort(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    fprintf(stderr, "[hle] the guest called abort()\n");
    p2_runtime_request_exit(134);
    return 0;
}

/* ---- C++ stream and locale initialisation --------------------------------
 *
 * The game's static initialisers pull in the C++ iostream/locale machinery, whose
 * implementation ships inside Sony's libc. The guest's iostream objects and its
 * _Locinfo objects live in the guest's own memory, so the constructors here have
 * nothing to build in the HLE: what the observed calls need is that they return,
 * and that the locale *state* accessors return a pointer to a zeroed state the
 * caller can read (it reads +0x48 of it: docs/BOOTLOG.md). Anything these objects
 * are later used for will be measured when it happens, and docs/MODULES.md marks
 * the group `partial` until then. */
static struct {
    uint64_t align;
    unsigned char bytes[256];
} g_pwc_state, g_pmb_state;

static uint64_t h_getpwcstate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (uint64_t)(uintptr_t)&g_pwc_state;
}

static uint64_t h_getpmbstate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (uint64_t)(uintptr_t)&g_pmb_state;
}

/* The PS4's `struct lconv` is not the host's: the caller in
 * std::numpunct's initialiser reads a `char *` at +0x48 and another at +0x58 and
 * takes the first character of each as the decimal point and the thousands
 * separator (guest 0x782ef7: `mov 0x48(%r15),%rax ; mov (%rax),%al`). The host's
 * glibc lconv has `char` fields there, so returning the host pointer handed the
 * guest 0x7f7f7f7f7f7f (CHAR_MAX bytes read as an address) and it faulted.
 * The table below is therefore pointer-per-slot over the range the guest
 * indexes, with "." and "," in the two slots it reads and empty strings
 * everywhere else; docs/MODULES.md records this as measured-but-partial, because
 * no other offset has been observed yet. */
static const char k_dot[] = ".";
static const char k_comma[] = ",";
static const char k_empty[] = "";

static struct {
    const char *slot[13];
} g_lconv = {{k_dot, k_comma, k_empty, k_empty, k_empty, k_empty, k_empty,
              k_empty, k_empty, k_dot, k_empty, k_comma, k_empty}};

typedef char p2_lconv_covers_0x58[sizeof(g_lconv) > 0x58 ? 1 : -1];

static uint64_t h_localeconv(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (uint64_t)(uintptr_t)&g_lconv;
}

/* ---- wide strings -------------------------------------------------------
 *
 * This platform's wchar_t is two bytes, measured rather than assumed: the wide
 * string wcslen() is handed at guest 0x971330 is `53 00 6f 00 75 00 6e 00 64 00`
 * ("Sound" as UTF-16, docs/BOOTLOG.md). Host wchar_t is four bytes, so these
 * cannot be the host functions. */
typedef uint16_t p2_wchar;

static uint64_t h_wcslen(uint64_t s, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!s)
        return 0;
    const p2_wchar *p = (const p2_wchar *)(uintptr_t)s;
    size_t n = 0;
    while (p[n])
        n++;
    return (uint64_t)n;
}

static uint64_t h_wcscmp(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    const p2_wchar *x = (const p2_wchar *)(uintptr_t)a;
    const p2_wchar *y = (const p2_wchar *)(uintptr_t)b;
    if (!x || !y)
        return (uint64_t)(int64_t)((x ? 1 : 0) - (y ? 1 : 0));
    while (*x && *x == *y) {
        x++;
        y++;
    }
    return (uint64_t)(int64_t)((int32_t)*x - (int32_t)*y);
}

/* libc's internal mbtowc: convert one multibyte (UTF-8) character to a 16-bit
 * wide character. The guest calls it as _Mbtowcx(pwc, s, n, state) and advances
 * by the return value, so the byte count has to be right, not just the value. */
static uint64_t h_mbtowcx(uint64_t pwc, uint64_t s, uint64_t n, uint64_t state, uint64_t e,
                          uint64_t f)
{
    (void)state; (void)e; (void)f;
    if (!s)
        return 0;
    const unsigned char *p = (const unsigned char *)(uintptr_t)s;
    if (n == 0)
        return 0;
    if (p[0] == 0) {
        if (pwc)
            *(p2_wchar *)(uintptr_t)pwc = 0;
        return 0;
    }
    unsigned cp = p[0];
    size_t len = 1;
    if (cp >= 0xF0 && n >= 4) {
        cp &= 0x07;
        len = 4;
    } else if (cp >= 0xE0 && n >= 3) {
        cp &= 0x0F;
        len = 3;
    } else if (cp >= 0xC0 && n >= 2) {
        cp &= 0x1F;
        len = 2;
    }
    for (size_t i = 1; i < len; i++)
        cp = (cp << 6) | (unsigned)(p[i] & 0x3F);
    if (pwc) {
        /* UTF-16: a supplementary character becomes a surrogate pair, and the
         * second unit is kept in the caller's state object. Characters the
         * locale state has room for are the BMP ones, which is all this game's
         * text uses; the pair is written so a 4-byte sequence still advances. */
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            p2_wchar *out = (p2_wchar *)(uintptr_t)pwc;
            out[0] = (p2_wchar)(0xD800 | (cp >> 10));
            out[1] = (p2_wchar)(0xDC00 | (cp & 0x3FF));
        } else {
            *(p2_wchar *)(uintptr_t)pwc = (p2_wchar)cp;
        }
    }
    return (uint64_t)len;
}

static uint64_t h_return_zero(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;
}

/* printf-family: the guest's own logging goes through libc's vsnprintf.
 *
 * Measured 2026-12-04: the engine's log sink (guest 0x371ad0 -> 0x3712a2) calls
 * libc NID 0x43657E8AABE3802D (encoded Q2V+iqvjgC0) 626 times in an 8 s run, and
 * the run that reaches the app driver's exit prints "OrbisAppDriver::DoExit():
 * %d" through it. Unimplemented, that answered 0 and left the messages empty, so
 * a run could not say why the game stopped. The guest's va_list is the System V
 * x86-64 one, so the host's vsnprintf formats it directly; the result is also
 * echoed with a [game] prefix, which is what makes the guest's own account of a
 * failure readable without a console. */
uint64_t p2_guest_last_rbp(void);
void p2_ring_dump_tid(long tid, unsigned count);

static unsigned g_guest_log_lines;

/* Read guest text for the gated report, through the mapping the HLE already validates,
 * so a NULL or half-mapped pointer ends the string instead of faulting in the hook. */
static void gate_text(uint64_t ptr, char *out, size_t cap)
{
    out[0] = 0;
    if (cap < 2 || !ptr)
        return;
    size_t n = 0;
    while (n + 1 < cap && n < 96) {
        if (!p2_hle_guest_pointer(ptr + (uint64_t)n, 1))
            break;
        char c = *(const char *)(uintptr_t)(ptr + (uint64_t)n);
        if (!c)
            break;
        out[n] = (c >= 0x20 && c < 0x7f) ? c : '.';
        n++;
    }
    out[n] = 0;
}

/* How many of the guest's formatted lines to echo; P2_GAME_LOG raises it (a run
 * that enumerates shader constants fills the default in a second). */
static unsigned guest_log_cap(void)
{
    static unsigned cap;
    if (!cap) {
        const char *env = getenv("P2_GAME_LOG");
        cap = env ? (unsigned)strtoul(env, NULL, 0) : 400u;
        if (!cap)
            cap = 400u;
    }
    return cap;
}

static uint64_t h_vsnprintf(uint64_t str, uint64_t size, uint64_t fmt, uint64_t ap, uint64_t e,
                            uint64_t f)
{
    (void)e; (void)f;
    if (!p2_hle_guest_pointer(fmt, 1))
        return 0;
    const char *format = (const char *)(uintptr_t)fmt;
    if (size == 0 || !p2_hle_guest_writable(str, 1))
        return 0;
    char *out = (char *)(uintptr_t)str;
    /* The list belongs to the caller, and copying it per call is the whole point: the
     * guest's format helper measures the result with `vsnprintf(NULL, 0, fmt, ap)` and then
     * formats again with the *same* object, which is safe only because the callee is not
     * supposed to advance the caller's copy (Sony's does not). Handing the guest's object
     * straight to the host's vsnprintf consumed it: after the measuring pass `gp_offset`
     * was already 48, so the second pass read past the six register slots and the two
     * longest resource names - exactly the two that need the heap path - were formatted
     * as "(null)|0" (docs/BOOTLOG.md (aw)). Copy the 24-byte System V list instead. */
    va_list call;
    memcpy(&call, (const void *)(uintptr_t)ap, sizeof(call));
    /* The probe reads the same unmodified copy, so it reports what the guest passed. */
    va_list saved;
    va_copy(saved, call);
    int n = vsnprintf(out, (size_t)size, format, call);
    va_end(call);
    /* A line whose %s argument is NULL names the code that handed the log a null
     * string; the guest caller is what locates it. Gated. */
    if (n > 0 && strstr(out, "(null)")) {
        const char *gate = getenv("P2_TRIE_DBG");
        if (gate && *gate && *gate != '0') {
            fprintf(stderr, "[gate] guest log with a NULL %%s from guest 0x%llx: %.120s\n",
                    (unsigned long long)p2_guest_active_caller(), out);
            /* The record this line is about came back null from a guest lookup.
             * Re-arm the INT3 sample so the next lookup and insert are captured:
             * the byte is restored before the instruction runs, so the guest's own
             * state is untouched. */
            const char *int3 = getenv("P2_INT3");
            if (int3 && *int3 && *int3 != '0')
                p2_int3_install();
            /* Which argument was NULL: the format and the first four varargs as the guest
             * passed them, plus any of them that is a guest string. */
            char fmt_show[96];
            snprintf(fmt_show, sizeof(fmt_show), "%s", (const char *)(uintptr_t)fmt);
            for (char *q = fmt_show; *q; q++)
                if (*q == '\n' || *q == '\r')
                    *q = ' ';
            va_list probe;
            va_copy(probe, saved);
            /* The guest's va_list, field by field. On System V x86-64 it is
             * {gp_offset, fp_offset, overflow_arg_area, reg_save_area}; when a %s reads 0
             * while the caller's spilled register holds a real name, the offset -- not the
             * data -- is what is wrong, and only the raw fields can tell the two apart. */
            if (p2_hle_guest_pointer(ap, 24)) {
                const uint32_t *hdr = (const uint32_t *)(uintptr_t)ap;
                uint64_t save = *(const uint64_t *)(uintptr_t)(ap + 16);
                uint64_t over = *(const uint64_t *)(uintptr_t)(ap + 8);
                fprintf(stderr,
                        "[gate]   va_list 0x%llx gp %u fp %u overflow 0x%llx save 0x%llx",
                        (unsigned long long)ap, hdr[0], hdr[1], (unsigned long long)over,
                        (unsigned long long)save);
                for (int k = 0; k < 6; k++) {
                    uint64_t v = 0;
                    if (save && p2_hle_guest_pointer(save + (uint64_t)k * 8, 8))
                        v = *(const uint64_t *)(uintptr_t)(save + (uint64_t)k * 8);
                    fprintf(stderr, " g%d=0x%llx", k, (unsigned long long)v);
                }
                fprintf(stderr, " | overflow:");
                for (int k = 0; k < 4; k++) {
                    uint64_t v = 0;
                    if (over && p2_hle_guest_pointer(over + (uint64_t)k * 8, 8))
                        v = *(const uint64_t *)(uintptr_t)(over + (uint64_t)k * 8);
                    fprintf(stderr, " o%d=0x%llx", k, (unsigned long long)v);
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "[gate]   format \"%s\" fmt 0x%llx dst 0x%llx", fmt_show,
                    (unsigned long long)fmt, (unsigned long long)str);
            for (int k = 0; k < 4; k++) {
                uint64_t v = va_arg(probe, uint64_t);
                char as_str[40];
                int ok = v && p2_hle_guest_pointer(v, 1);
                if (ok) {
                    int j = 0;
                    for (; j < 32; j++) {
                        if (!p2_hle_guest_pointer(v + (uint64_t)j, 1)) { ok = 0; break; }
                        char c = *(const char *)(uintptr_t)(v + (uint64_t)j);
                        if (!c) break;
                        if (c < 0x20 || c > 0x7e) { ok = 0; break; }
                        as_str[j] = c;
                    }
                    as_str[ok ? j : 0] = 0;
                }
                if (ok)
                    fprintf(stderr, " a%d=0x%llx(\"%s\")", k, (unsigned long long)v, as_str);
                else
                    fprintf(stderr, " a%d=0x%llx", k, (unsigned long long)v);
            }
            va_end(probe);
            fprintf(stderr, "\n");
            /* The registry key format is name|number, and it exists once in the image
             * (guest 0x971601), so a call carrying it is a record's key build. The record
             * and the name object the %s was read from live in the caller's frame: dump
             * every frame whose [rbp-0x2f0] is a readable record so the frame that left
             * the name NULL is named instead of inferred from a return address. */
            if (strcmp(fmt_show, "%s|%d") == 0) {
                /* The format is the image's one literal, and the call carries (NULL, 0) while
                 * the record in the nearest frame has a real name: the pair was saved
                 * somewhere earlier and formatted later. The saved arguments would sit next to
                 * the format pointer, so look for that pointer in the guest stack window and
                 * print what surrounds each hit instead of guessing which frame owns it. */
                uint64_t top = p2_guest_last_rbp();
                /* A captured rbp can be garbage (-1 was measured), and `top + off` then wraps
                 * into a mapped low address, so the window is only walked when the frame
                 * pointer is itself a readable guest address. */
                if (top < 0x10000 || (top & 7) || !p2_hle_guest_pointer(top, 16))
                    top = 0;
                for (long off = -0x800; top && off <= 0x100; off += 8) {
                    const uint64_t *slot = (const uint64_t *)(uintptr_t)(top + (uint64_t)off);
                    if (!p2_hle_guest_pointer((uint64_t)(uintptr_t)slot, 8))
                        continue;
                    char probe_fmt[8];
                    gate_text(*slot, probe_fmt, sizeof(probe_fmt));
                    if (strcmp(probe_fmt, "%s|%d") != 0)
                        continue;
                    fprintf(stderr, "[gate]   saved fmt at rbp%+ld:", off);
                    for (int k = -3; k <= 3; k++) {
                        const uint64_t *q = slot + k;
                        if (!p2_hle_guest_pointer((uint64_t)(uintptr_t)q, 8))
                            continue;
                        fprintf(stderr, " %+d:0x%llx", k, (unsigned long long)*q);
                    }
                    fprintf(stderr, "\n");
                }
                uint64_t fp = p2_guest_last_rbp();
                unsigned shown = 0;
                for (int depth = 0; depth < 12 && fp && shown < 4 && p2_hle_guest_pointer(fp, 16);
                     depth++) {
                    uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
                    uint64_t nxt = *(const uint64_t *)(uintptr_t)fp;
                    uint64_t rec = 0;
                    if (p2_hle_guest_pointer(fp - 0x2f0, 8))
                        rec = *(const uint64_t *)(uintptr_t)(fp - 0x2f0);
                    /* Every frame, unconditionally: the frame that builds the provisional key
                     * can be the one whose record slot is 0, and skipping it is what made an
                     * earlier pass read the next record's name as "the" name. */
                    if (p2_hle_guest_pointer(fp - 0x168, 24)) {
                        uint64_t d = *(const uint64_t *)(uintptr_t)(fp - 0x168);
                        uint64_t sz = *(const uint64_t *)(uintptr_t)(fp - 0x158);
                        uint64_t cap = *(const uint64_t *)(uintptr_t)(fp - 0x150);
                        /* cap < 0x10 is the short-string form: the characters live in the
                         * object itself, so that address is the data pointer std::string
                         * hands to %s. Above it the pointer is the data. */
                        uint64_t data = cap < 0x10 ? fp - 0x168 : d;
                        char txt[120];
                        gate_text(data, txt, sizeof(txt));
                        uint32_t m14 = 0, m18 = 0;
                        if (rec && p2_hle_guest_pointer(rec + 0x14, 8)) {
                            m14 = *(const uint32_t *)(uintptr_t)(rec + 0x14);
                            m18 = *(const uint32_t *)(uintptr_t)(rec + 0x18);
                        }
                        fprintf(stderr,
                                "[gate]   key frame %d ret 0x%llx record 0x%llx +0x14 %u +0x18 %u "
                                "name[d=0x%llx s=%llu c=0x%llx] \"%s\"\n",
                                depth, (unsigned long long)ret, (unsigned long long)rec, m14, m18,
                                (unsigned long long)data, (unsigned long long)sz,
                                (unsigned long long)cap, txt);
                        shown++;
                    }
                    if (!nxt || nxt <= fp)
                        break;
                    fp = nxt;
                }
            }
            p2_ring_dump_tid((long)syscall(SYS_gettid), 6);
            /* The logging wrapper's caller is what decides the empty name, so walk the
             * guest frame chain here instead of guessing from the wrapper's address. */
            uint64_t fp = p2_guest_last_rbp();
            fprintf(stderr, "[gate]   guest backtrace:");
            for (int depth = 0; depth < 8 && fp && p2_hle_guest_pointer(fp, 16); depth++) {
                uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
                uint64_t nxt = *(const uint64_t *)(uintptr_t)fp;
                /* Every frame also reports the std::string-shaped triple the logging frame
                 * uses (data, size, capacity at -0x168/-0x158/-0x150); the frame whose data
                 * reads 0 is the one that built the name. */
                uint64_t d = 0, l = 0, c = 0;
                if (p2_hle_guest_pointer(fp - 0x168, 24)) {
                    d = *(const uint64_t *)(uintptr_t)(fp - 0x168);
                    l = *(const uint64_t *)(uintptr_t)(fp - 0x158);
                    c = *(const uint64_t *)(uintptr_t)(fp - 0x150);
                }
                fprintf(stderr, " [%d] 0x%llx(d=0x%llx s=%llu c=%llu)", depth,
                        (unsigned long long)ret, (unsigned long long)d, (unsigned long long)l,
                        (unsigned long long)c);
                if (!nxt || nxt <= fp)
                    break;
                fp = nxt;
            }
            fprintf(stderr, "\n");
        }
    }
    if (g_guest_log_lines < guest_log_cap() && n > 0) {
        g_guest_log_lines++;
        /* P2_GAME_CALLER=1 names the guest instruction each printed line came from, so a
         * message that is the last thing a path prints (the image loader's warnings) can
         * be traced to its code without a symbol table: the caller is the guest return
         * address into the frame that called this formatter. */
        {
            static int caller_on = -1;
            if (caller_on < 0) {
                const char *e = getenv("P2_GAME_CALLER");
                caller_on = e && *e && *e != '0';
            }
            if (caller_on) {
                fprintf(stderr, "<%llx> tid=%ld ", (unsigned long long)p2_guest_active_caller(),
                        (long)syscall(SYS_gettid));
                /* A warning that is the last thing a path prints needs the frames above the
                 * formatter, not just its immediate caller: walk the guest frame chain so the
                 * image loader's own return addresses are named. */
                if (strstr(out, "WARN")) {
                    uint64_t fp = p2_guest_last_rbp();
                    fprintf(stderr, "[game] chain:");
                    for (int depth = 0; depth < 14 && fp && p2_hle_guest_pointer(fp, 16); depth++) {
                        uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
                        uint64_t nxt = *(const uint64_t *)(uintptr_t)fp;
                        fprintf(stderr, " 0x%llx", (unsigned long long)ret);
                        if (!nxt || nxt <= fp)
                            break;
                        fp = nxt;
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
        fprintf(stderr, "[game] %s", out);
        if (out[n - 1] != '\n')
            fputc('\n', stderr);
        /* The guest builds a key, logs it, then inserts it, so arming the record gate as
         * this line is logged puts the filter on the next record's key build. Gated: with
         * P2_TRIE_DBG off no byte is ever touched. */
        const char *gate = getenv("P2_TRIE_DBG");
        if (gate && *gate && *gate != '0')
            p2_int3_nullkey_rearm();
    }
    va_end(saved);
    return (uint64_t)(unsigned)n;
}


/* strtol and snprintf: both were answered by the unimplemented-import path (0) in the
 * 2026-12-05 runs -- 500 calls to 0xCE57C41FC166C940 with (ptr, NULL, 10) from guest
 * 0x4a8373, and 30 calls to 0xBB45CEB2E3A63B37 with (buf, size, fmt, ...) from guest
 * 0x37164a. A zero answer is indistinguishable from success for either call, and both
 * leave the guest's data wrong instead of telling it so, so both are implemented.
 *
 * The dispatcher hands this layer six integer arguments and no register save area, so
 * snprintf can forward at most three integer/pointer varargs. A floating-point
 * conversion cannot be served that way; when the format asks for one the gated trace
 * says so rather than writing text that looks formatted. */
static uint64_t h_strtol(uint64_t str, uint64_t end, uint64_t base, uint64_t d, uint64_t e,
                         uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(str, 1))
        return 0;
    char *endp = NULL;
    long v = strtol((const char *)(uintptr_t)str, &endp, (int)base);
    if (end && p2_hle_guest_writable(end, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)end = (uint64_t)(uintptr_t)endp;
    return (uint64_t)(int64_t)v;
}

/* ---- conversions, strings and the sort ----------------------------------- */

/* strtoul(const char *s, char **end, int base) -> unsigned long, libc NID
 * 0xCE57C41FC166C940 (`_Stoul` in Sony's own symbol table).
 *
 * The image imports `strtol` (0x9979718662CD30F8) and `_Stoul` separately, and
 * until this pass the table held one entry named `strtol` at `_Stoul`'s NID: the
 * signed conversion answered 0 for every call and the unsigned one clamped at
 * LONG_MAX. Both are now registered under their own NID with their own handler. */
static uint64_t h_strtoul(uint64_t str, uint64_t end, uint64_t base, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(str, 1))
        return 0;
    char *endp = NULL;
    unsigned long v = strtoul((const char *)(uintptr_t)str, &endp, (int)base);
    if (end && p2_hle_guest_writable(end, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)end = (uint64_t)(uintptr_t)endp;
    return (uint64_t)v;
}

/* _Stolx(const char *s, char **end, int base, int *errno_out) -> long, libc NID
 * 0x11CC2277AC093216.
 *
 * Called from guest 0x781368 - the front end's own number parser - 1,673 times in one
 * 60 s run (5,031 in a longer sample), and answered 0 by the unimplemented path, so
 * every value it parsed came back as zero with no error. It is the libstdc++/libc++abi
 * internal form of `strtol`: the same conversion, with the conversion's errno reported
 * through the caller's own `int*` instead of the thread's. The pointer is written 0 for
 * a clean parse and ERANGE for an out-of-range one (which is the condition glibc sets
 * errno for), and `end` is the guest's `char**` the way the sibling handlers write it. */
static uint64_t h_stolx(uint64_t str, uint64_t end, uint64_t base, uint64_t err, uint64_t e,
                        uint64_t f)
{
    (void)e; (void)f;
    if (!str || !p2_hle_guest_pointer(str, 1))
        return 0;
    if (err && p2_hle_guest_writable(err, sizeof(int32_t)))
        *(int32_t *)(uintptr_t)err = 0;
    char *endp = NULL;
    errno = 0;
    long v = strtol((const char *)(uintptr_t)str, &endp, (int)base);
    if (errno == ERANGE && err && p2_hle_guest_writable(err, sizeof(int32_t)))
        *(int32_t *)(uintptr_t)err = ERANGE;
    if (end && p2_hle_guest_writable(end, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)end = (uint64_t)(uintptr_t)endp;
    return (uint64_t)(int64_t)v;
}

/* strcat(char *dst, const char *src) -> char*. The guest buffer is checked at both
 * ends before anything is written: every one of these string calls is reachable
 * from the loader's own path parsing, where a pointer register can be a leftover. */
static uint64_t h_strcat(uint64_t dst, uint64_t src, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(dst, 1) || !p2_hle_guest_pointer(src, 1))
        return dst;
    size_t have = strlen((const char *)(uintptr_t)dst);
    size_t add = strlen((const char *)(uintptr_t)src);
    if (!p2_hle_guest_writable(dst, have + add + 1))
        return dst;
    memcpy((char *)(uintptr_t)dst + have, (const char *)(uintptr_t)src, add + 1);
    return dst;
}

static uint64_t h_strncat(uint64_t dst, uint64_t src, uint64_t n, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(dst, 1) || !p2_hle_guest_pointer(src, 1))
        return dst;
    size_t have = strlen((const char *)(uintptr_t)dst);
    size_t want = (size_t)n;
    size_t add = strnlen((const char *)(uintptr_t)src, want);
    if (!p2_hle_guest_writable(dst, have + add + 1))
        return dst;
    memcpy((char *)(uintptr_t)dst + have, (const char *)(uintptr_t)src, add);
    ((char *)(uintptr_t)dst)[have + add] = 0;
    return dst;
}

static uint64_t h_strcspn(uint64_t s, uint64_t reject, uint64_t c, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(s, 1) || !p2_hle_guest_pointer(reject, 1))
        return 0;
    return (uint64_t)strcspn((const char *)(uintptr_t)s, (const char *)(uintptr_t)reject);
}

/* The wide-string copies and the comparison: the guest's wchar_t is 16 bits in this
 * image (libc.c's _Wctombx converts that width and the regex class table above is
 * char16_t), while the host's is 32 bits, so these walk units instead of handing a
 * guest buffer to the host's wcs* routines. */
static uint64_t h_wcscpy(uint64_t dst, uint64_t src, uint64_t c, uint64_t d, uint64_t e,
                         uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(dst, sizeof(char16_t)) ||
        !p2_hle_guest_pointer(src, sizeof(char16_t)))
        return dst;
    char16_t *out = (char16_t *)(uintptr_t)dst;
    const char16_t *in = (const char16_t *)(uintptr_t)src;
    size_t i = 0;
    do {
        if (!p2_hle_guest_writable((uint64_t)(uintptr_t)(out + i), sizeof(char16_t)))
            break;
        out[i] = in[i];
    } while (in[i] && ++i < 0x100000u);
    return dst;
}

static uint64_t h_wcsncpy(uint64_t dst, uint64_t src, uint64_t n, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(dst, sizeof(char16_t)) ||
        !p2_hle_guest_pointer(src, sizeof(char16_t)))
        return dst;
    char16_t *out = (char16_t *)(uintptr_t)dst;
    const char16_t *in = (const char16_t *)(uintptr_t)src;
    for (size_t i = 0; i < (size_t)n; i++) {
        if (!p2_hle_guest_writable((uint64_t)(uintptr_t)(out + i), sizeof(char16_t)))
            break;
        out[i] = in[i];
        if (!in[i]) {
            for (size_t k = i + 1; k < (size_t)n; k++) {
                if (!p2_hle_guest_writable((uint64_t)(uintptr_t)(out + k), sizeof(char16_t)))
                    break;
                out[k] = 0;
            }
            break;
        }
    }
    return dst;
}

static uint64_t h_wcsncmp(uint64_t a, uint64_t b, uint64_t n, uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(a, sizeof(char16_t)) || !p2_hle_guest_pointer(b, sizeof(char16_t)))
        return 0;
    const char16_t *x = (const char16_t *)(uintptr_t)a;
    const char16_t *y = (const char16_t *)(uintptr_t)b;
    for (size_t i = 0; i < (size_t)n; i++) {
        if (x[i] != y[i])
            return (uint64_t)(int64_t)((int32_t)x[i] - (int32_t)y[i]);
        if (!x[i])
            break;
    }
    return 0;
}

/* puts(const char *s) -> int: the line goes to this port's stdout, which is where the
 * guest's console output already lands (the engine's own log lines). The byte count
 * is bounded by the guest mapping so a missing terminator cannot run off it. */
static uint64_t h_puts(uint64_t s, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_pointer(s, 1))
        return (uint64_t)-1;
    const char *p = (const char *)(uintptr_t)s;
    size_t n = 0;
    while (n < 0x100000u && p2_hle_guest_pointer(s + n, 1) && p[n])
        n++;
    fwrite(p, 1, n, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    return 0;
}

/* qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)).
 *
 * The comparator is guest code, so it is called through p2_hle_call_guest with the
 * calling thread's guest TLS installed; heapsort needs no extra memory beyond one
 * element and runs the comparator O(n log n) times. A non-writable or wrapped range
 * is left untouched rather than faulting: qsort has no error return. */
static int qsort_cmp(uint64_t fn, const uint8_t *x, const uint8_t *y)
{
    return (int)(int32_t)(uint32_t)p2_hle_call_guest(fn, (uint64_t)(uintptr_t)x,
                                                    (uint64_t)(uintptr_t)y);
}

static void qsort_sift(uint8_t *base, size_t root, size_t end, size_t size, uint64_t fn,
                       uint8_t *tmp)
{
    while (root * 2 + 1 <= end) {
        size_t child = root * 2 + 1;
        if (child + 1 <= end && qsort_cmp(fn, base + child * size, base + (child + 1) * size) < 0)
            child++;
        if (qsort_cmp(fn, base + root * size, base + child * size) >= 0)
            return;
        memcpy(tmp, base + root * size, size);
        memcpy(base + root * size, base + child * size, size);
        memcpy(base + child * size, tmp, size);
        root = child;
    }
}

static uint64_t h_qsort(uint64_t base, uint64_t nmemb, uint64_t size, uint64_t fn, uint64_t e,
                        uint64_t f)
{
    (void)e; (void)f;
    if (nmemb < 2 || size == 0 || !fn)
        return 0;
    if (nmemb > UINT64_MAX / size)
        return 0;
    uint64_t bytes = nmemb * size;
    if (!p2_hle_guest_writable(base, bytes))
        return 0;
    uint8_t *tmp = malloc((size_t)size);
    if (!tmp)
        return 0;
    uint8_t *a = (uint8_t *)(uintptr_t)base;
    size_t n = (size_t)nmemb, sz = (size_t)size;
    for (size_t start = n / 2; start-- > 0;)
        qsort_sift(a, start, n - 1, sz, fn, tmp);
    for (size_t end = n - 1; end > 0; end--) {
        memcpy(tmp, a, sz);
        memcpy(a, a + end * sz, sz);
        memcpy(a + end * sz, tmp, sz);
        qsort_sift(a, 0, end - 1, sz, fn, tmp);
    }
    free(tmp);
    return 0;
}

static uint64_t h_snprintf(uint64_t str, uint64_t size, uint64_t fmt, uint64_t a, uint64_t b,
                           uint64_t c)
{
    if (!p2_hle_guest_pointer(fmt, 1) || size == 0 || !p2_hle_guest_writable(str, 1))
        return 0;
    const char *format = (const char *)(uintptr_t)fmt;
    if (strchr(format, '%')) {
        /* Only integer/pointer conversions are served (see above). */
        static unsigned reported;
        const char *on = getenv("P2_TRIE_DBG");
        for (const char *q = format; *q; q++) {
            if (*q != '%' || q[1] == '%')
                continue;
            if (strchr("fFeEgGaA", q[1]) && on && *on && *on != '0' && reported < 8) {
                reported++;
                fprintf(stderr, "[libc] snprintf format needs a floating-point argument, which "
                                "this dispatcher cannot forward: \"%s\"\n", format);
                break;
            }
        }
    }
    /* Real ABI-ordered formatting: the three varargs this call actually carries
     * (rcx, r8, r9) are read as the guest passed them, so `"%s|%d"` gets the real
     * string instead of whatever the host's three-argument forward saw. */
    return (uint64_t)(unsigned)p2_format_snprintf((char *)(uintptr_t)str, (size_t)size, format, a,
                                                  b, c);
}

/* ---- wide-string routines ------------------------------------------------- */
/* wchar_t is 2 bytes on the PS4, so a count is a count of 16-bit units. The RSB
 * resource lookup compares resource names with wmemcmp (36 calls in the
 * 2026-12-05 run), so an answer of 0 there means "every name matches". */
static uint64_t h_wmemcmp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                          uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    const uint16_t *a = (const uint16_t *)(uintptr_t)a1;
    const uint16_t *b = (const uint16_t *)(uintptr_t)a2;
    for (size_t i = 0; i < (size_t)a3; i++) {
        if (a[i] != b[i])
            return a[i] < b[i] ? (uint64_t)(int64_t)-1 : 1;
    }
    return 0;
}

static uint64_t h_wmemmove(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                           uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    return (uint64_t)(uintptr_t)memmove((void *)(uintptr_t)a1, (const void *)(uintptr_t)a2,
                                        (size_t)a3 * sizeof(uint16_t));
}

static uint64_t h_wmemset(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                          uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    uint16_t *p = (uint16_t *)(uintptr_t)a1;
    for (size_t i = 0; i < (size_t)a3; i++)
        p[i] = (uint16_t)a2;
    return a1;
}

static uint64_t h_wmemchr(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                          uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    const uint16_t *p = (const uint16_t *)(uintptr_t)a1;
    for (size_t i = 0; i < (size_t)a3; i++)
        if (p[i] == (uint16_t)a2)
            return a1 + i * sizeof(uint16_t);
    return 0;
}

/* strcasecmp: NID 0x015EA2A4235AE11C, which shadPS4's aerolib lists as
 * STUB("AV6ipCNa4Rw", strcasecmp). The guest calls it twice on two C strings; the
 * answer is the sign of the ASCII case-insensitive difference, and a zero answer
 * means "equal", so returning a constant would silently equate two different
 * names. */
static uint64_t h_strcasecmp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (!p2_hle_guest_pointer(a1, 1) || !p2_hle_guest_pointer(a2, 1))
        return 0;
    const unsigned char *s = (const unsigned char *)(uintptr_t)a1;
    const unsigned char *t = (const unsigned char *)(uintptr_t)a2;
    for (;;) {
        int c = *s++, d = *t++;
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (d >= 'A' && d <= 'Z')
            d += 'a' - 'A';
        if (c != d || !c)
            return (uint64_t)(int64_t)(c - d);
    }
}

/* sscanf: measured at guest 0x3ec1aa with ("20.0", "%lf", out) - 2 calls, so the
 * subset below is the measured surface and a little around it. A conversion this
 * parser does not know stops the scan with what has been assigned so far and says
 * so once behind the gate, which is a smaller lie than reporting success and
 * leaving the out-pointer untouched. Assignments beyond the four integer
 * registers (rdx, rcx, r8, r9) cannot be served: the dispatcher does not capture
 * the guest stack. Numbers are parsed by the host's strtod/strtoll, which also
 * advance past exactly the characters that belong to the number. */
static uint64_t h_sscanf(uint64_t str, uint64_t fmt, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4)
{
    if (!p2_hle_guest_pointer(str, 1) || !p2_hle_guest_pointer(fmt, 1))
        return (uint64_t)-1;
    const char *s = (const char *)(uintptr_t)str;
    const char *f = (const char *)(uintptr_t)fmt;
    uint64_t args[4] = {a1, a2, a3, a4};
    unsigned argi = 0;
    int assigned = 0;
    unsigned reported = 0;
    while (*f) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*s))
                s++;
            f++;
            continue;
        }
        if (*f != '%') {
            if (*s != *f)
                break; /* literal mismatch ends the scan, as the host's does */
            s++;
            f++;
            continue;
        }
        f++;
        if (*f == '%') {
            if (*s != '%')
                break;
            s++;
            f++;
            continue;
        }
        int suppress = 0;
        if (*f == '*') {
            suppress = 1;
            f++;
        }
        /* The width is parsed and skipped: no measured call uses one, and a
         * bounded numeric read would need its own scanner. */
        int width = 0;
        while (isdigit((unsigned char)*f))
            width = width * 10 + (*f++ - '0');
        (void)width;
        int longmod = 0; /* 0 none, 1 l, 2 ll */
        while (*f == 'h' || *f == 'l' || *f == 'z' || *f == 'j' || *f == 't') {
            if (*f == 'l' && f[1] == 'l')
                longmod = 2;
            else if (*f == 'l')
                longmod = longmod < 1 ? 1 : longmod;
            f++;
        }
        char conv = *f++;
        if (!conv)
            break;
        if (!suppress && argi >= 4) {
            const char *on = getenv("P2_TRIE_DBG");
            if (on && *on && *on != '0' && reported < 4) {
                reported++;
                fprintf(stderr, "[libc] sscanf: format \"%s\" wants more out-pointers than "
                                "the four integer registers carry\n",
                        (const char *)(uintptr_t)fmt);
            }
            break;
        }
        if (conv == 's') {
            while (isspace((unsigned char)*s))
                s++;
            const char *start = s;
            while (*s && !isspace((unsigned char)*s))
                s++;
            if (s == start)
                break;
            if (!suppress) {
                size_t n = (size_t)(s - start);
                if (!p2_hle_guest_writable(args[argi], n + 1))
                    break;
                memcpy((void *)(uintptr_t)args[argi], start, n);
                ((char *)(uintptr_t)args[argi])[n] = '\0';
                argi++;
                assigned++;
            }
            continue;
        }
        if (conv == 'f' || conv == 'e' || conv == 'g') {
            char *end;
            double v = strtod(s, &end);
            if (end == s)
                break;
            if (!suppress) {
                if (!p2_hle_guest_writable(args[argi], longmod ? 8 : 4))
                    break;
                if (longmod)
                    *(double *)(uintptr_t)args[argi] = v;
                else
                    *(float *)(uintptr_t)args[argi] = (float)v;
                argi++;
                assigned++;
            }
            s = end;
            continue;
        }
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' ||
            conv == 'o') {
            int base = (conv == 'x' || conv == 'X') ? 16 : conv == 'o' ? 8
                                             : conv == 'i' ? 0
                                                           : 10;
            char *end;
            long long v = strtoll(s, &end, base);
            if (end == s)
                break;
            if (!suppress) {
                if (!p2_hle_guest_writable(args[argi], 8))
                    break;
                if (longmod == 0)
                    *(int *)(uintptr_t)args[argi] = (int)v;
                else if (longmod == 1)
                    *(long *)(uintptr_t)args[argi] = (long)v;
                else
                    *(long long *)(uintptr_t)args[argi] = v;
                argi++;
                assigned++;
            }
            s = end;
            continue;
        }
        if (conv == 'c') {
            if (!*s)
                break;
            if (!suppress) {
                if (!p2_hle_guest_writable(args[argi], 1))
                    break;
                *(char *)(uintptr_t)args[argi] = *s;
                argi++;
                assigned++;
            }
            s++;
            continue;
        }
        /* Unknown conversion: report it once and stop with what was assigned. */
        const char *on = getenv("P2_TRIE_DBG");
        if (on && *on && *on != '0' && reported < 4) {
            reported++;
            fprintf(stderr, "[libc] sscanf: conversion '%%%c' is not served by this subset "
                            "(format \"%s\")\n",
                    conv, (const char *)(uintptr_t)fmt);
        }
        break;
    }
    if (!assigned && !*s)
        return (uint64_t)-1; /* input failure before the first conversion */
    return (uint64_t)assigned;
}

/* sprintf: measured at guest 0x3af5b7 with (buf, "%d", int). Four varargs are the
 * four integer registers the dispatcher carries after (buf, fmt). */
static uint64_t h_sprintf(uint64_t buf, uint64_t fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (!p2_hle_guest_pointer(fmt, 1) || !buf || !p2_hle_guest_writable(buf, 1))
        return 0;
    return (uint64_t)(unsigned)p2_format_sprintf((char *)(uintptr_t)buf,
                                                 (const char *)(uintptr_t)fmt, a, b, c, d);
}

/* strncasecmp: the case-insensitive bounded compare, measured 4 calls from guest
 * 0x5d9eb1's neighbourhood (first at 0x3af40c's caller chain). Same reasoning as
 * strcasecmp: a constant would silently equate two different names. */
static uint64_t h_strncasecmp(uint64_t a1, uint64_t a2, uint64_t n, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    if (!n)
        return 0;
    if (!p2_hle_guest_pointer(a1, 1) || !p2_hle_guest_pointer(a2, 1))
        return 0;
    const unsigned char *s = (const unsigned char *)(uintptr_t)a1;
    const unsigned char *t = (const unsigned char *)(uintptr_t)a2;
    for (size_t i = 0; i < (size_t)n; i++) {
        int c = s[i], d = t[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (d >= 'A' && d <= 'Z')
            d += 'a' - 'A';
        if (c != d)
            return (uint64_t)(int64_t)(c - d);
        if (!c)
            return 0;
    }
    return 0;
}

/* rand/srand: the host generator. The PS4 libc's sequence differs (BSD's random
 * algorithm), and no measured caller depends on a specific value: the calls are
 * cosmetic variation (2 rand, 1 srand per run, docs/MODULES.md). */
static uint64_t h_rand(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (uint64_t)rand();
}

static uint64_t h_srand(uint64_t seed, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    srand((unsigned)seed);
    return 0;
}

/* time(t): seconds since the epoch, written through t when the guest passes one.
 * Measured with (NULL) from guest 0x701690. */
static uint64_t h_time(uint64_t t, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    time_t now = time(NULL);
    if (t && p2_hle_guest_writable(t, sizeof(uint64_t)))
        *(uint64_t *)(uintptr_t)t = (uint64_t)now;
    return (uint64_t)now;
}

/* _Iswctype(wc, desc): the BSD runetype test the guest's own _Getpctype table
 * answers, measured 48 calls (first from guest 0x5d9eb1, e.g. ('P', 0x9)). The
 * bit values are the same BSD ones the table is built with, so the answer is
 * "the character's class bits intersect desc". */
static uint64_t h_iswctype(uint64_t wc, uint64_t desc, uint64_t c, uint64_t d, uint64_t e,
                           uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!g_ctype_ready)
        build_ctype_table();
    if (wc > 0xff)
        return 0;
    return (g_ctype[wc + 1] & (unsigned short)desc) ? 1 : 0;
}

/* libc's internal wctomb: the inverse of _Mbtowcx above, measured once from
 * guest 0x782ac8 (docs/BOOTLOG.md (ay)) - before it existed the unimplemented
 * answer of 0 was dereferenced and the run stopped at guest 0x82af4a. The PS4's
 * wchar_t is 16 bits, so one unit encodes to 1..3 UTF-8 bytes; the return value
 * is that byte count, which is what the caller advances its buffer by. */
static uint64_t h_wctombx(uint64_t s, uint64_t wc, uint64_t state, uint64_t d, uint64_t e,
                          uint64_t f)
{
    (void)state; (void)d; (void)e; (void)f;
    uint32_t c = (uint32_t)wc & 0xffffu;
    if (c < 0x80u) {
        if (s)
            *(char *)(uintptr_t)s = (char)c;
        return 1;
    }
    if (c < 0x800u) {
        if (s) {
            ((unsigned char *)(uintptr_t)s)[0] = (unsigned char)(0xC0 | (c >> 6));
            ((unsigned char *)(uintptr_t)s)[1] = (unsigned char)(0x80 | (c & 0x3F));
        }
        return 2;
    }
    if (s) {
        ((unsigned char *)(uintptr_t)s)[0] = (unsigned char)(0xE0 | (c >> 12));
        ((unsigned char *)(uintptr_t)s)[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
        ((unsigned char *)(uintptr_t)s)[2] = (unsigned char)(0x80 | (c & 0x3F));
    }
    return 3;
}

const p2_hle_export p2_hle_libc[] = {
    {"libc", 0x409E7155F2A49E2Dull, "wmemcmp", h_wmemcmp},
    {"libc", 0x3688FD3EC26BB1AFull, "wmemmove", h_wmemmove},
    {"libc", 0x025F0C64987FE213ull, "wmemset", h_wmemset},
    {"libc", 0x7E75048C108D4555ull, "wmemchr", h_wmemchr},
    {"libc", 0x6F3404C72D7CF592ull, "_init_env", h_init_env},
    {"libc", 0xF06D8B07E037AF38ull, "atexit", h_atexit},
    {"libc", 0xB6CBC49A77A7CF8Full, "__cxa_atexit", h_cxa_atexit},
    {"libc", 0x1F67BCB7949C4067ull, "__cxa_finalize", h_cxa_finalize},
    {"libc", 0xDC63E98D0740313Cull, "__cxa_guard_acquire", h_guard_acquire},
    {"libc", 0xF6B01E00D4F6B721ull, "__cxa_guard_release", h_guard_release},
    {"libc", 0xD9E99A6A5B96CD4Cull, "__cxa_guard_abort", h_guard_abort},
    {"libc", 0xCEBD3DE04437F56Cull, "__cxa_pure_virtual", h_pure_virtual},

    {"libc", 0xD2195F5B53B801AEull, "localeconv", h_localeconv},
    {"libc", 0xCD2F78CB2251494Bull, "_Getpwcstate", h_getpwcstate},
    {"libc", 0x431A8AFC8769BA65ull, "_Getpmbstate", h_getpmbstate},
    {"libc", 0x86A8BCC8C382986Dull, "_ZNSt8_LocinfoC1EPKc", h_return_zero},
    {"libc", 0xA7A2EB1E321031D9ull, "_ZNSt8_LocinfoD1Ev", h_return_zero},
    {"libc", 0xFC197DFD26769E87ull, "_ZNSt6_WinitC1Ev", h_return_zero},
    {"libc", 0xB2A5B2B678587448ull, "_ZNSt8ios_base4InitC1Ev", h_return_zero},
    {"libc", 0x5A491ECB02C97205ull, "wcslen", h_wcslen},
    {"libc", 0xA4DB49744DF1E3D1ull, "wcscmp", h_wcscmp},
    {"libc", 0xFFD488854AF822EAull, "_Mbtowcx", h_mbtowcx},
    {"libc", 0xB2DBF54B704A7E0Cull, "_Wctombx", h_wctombx},
    {"libc", 0xADC40252BD046915ull, "_Getptoupper", h_getptoupper},
    {"libc", 0xD6E260A15AB76D05ull, "_Getptolower", h_getptolower},
    {"libc", 0xB143F58416A8B8ECull, "_Getpctype", h_getpctype},
    {"libc", 0x7CBDCED36CA96451ull, "wmemcpy", h_wmemcpy},
    {"libc", 0xB8C7A2D56F6EC8DAull, "exit", h_exit},
    {"libc", 0x2F54814E40BE0AFCull, "abort", h_abort},

    {"libc", 0x8105FEE060D08E93ull, "malloc", h_malloc},
    {"libc", 0xD97E5A8058CAC4C7ull, "calloc", h_calloc},
    {"libc", 0x63B689D6EC9D3CCAull, "realloc", h_realloc},
    {"libc", 0xB4886CAA3D2AB051ull, "free", h_free},
    {"libc", 0x5237F72B332F4662ull, "memalign", h_memalign},
    {"libc", 0x7154A4F72F1445B7ull, "posix_memalign", h_posix_memalign},
    {"libc", 0xD81B6483C936E198ull, "aligned_alloc", h_aligned_alloc},
    {"libc", 0x3437127DC619442Full, "malloc_usable_size", h_usable_size},

    {"libc", 0x7C99E9B955416CA9ull, "_Znwm", h_new},
    {"libc", 0x85D9B461F31AED34ull, "_Znam", h_new},
    {"libc", 0xCFE3FEC429D62C19ull, "_ZdlPv", h_delete},
    {"libc", 0x30B5A5F7448558D1ull, "_ZdaPv", h_delete},
    {"libc", 0x9580F3055139999Bull, "_ZdlPvm", h_delete},
    {"libc", 0x14EB79E5935A5499ull, "_ZdaPvm", h_delete},

    {"libc", 0x437541C425E1507Bull, "memcpy", h_memcpy},
    {"libc", 0xF8FE854461F82DF0ull, "memmove", h_memmove},
    {"libc", 0xF334C5BC120020DFull, "memset", h_memset},
    {"libc", 0x0DF8AF3C0AE1B9C8ull, "memcmp", h_memcmp},
    {"libc", 0xF2EF253F3504ABE5ull, "memchr", h_memchr},
    {"libc", 0x8F856258D1C4830Cull, "strlen", h_strlen},
    {"libc", 0xE6336E6F0E2F9400ull, "strnlen", h_strnlen},
    {"libc", 0x43657E8AABE3802Dull, "vsnprintf", h_vsnprintf},
    {"libc", 0xBB45CEB2E3A63B37ull, "snprintf", h_snprintf},
    /* The same formatter under the libc-stub NID the game links for it
     * (shadPS4's libSceLibcInternal calls it internal_snprintf there; this
     * image names the stub "libc"): 6 calls, first from guest 0x5fd577 with
     * (buf, 0x80, "/v1/users/%s/presence/gameStatus", ...). */
    {"libc", 0x78B743C3A974FDB5ull, "snprintf", h_snprintf},
    {"libc", 0xB5C562E528AF17B4ull, "sprintf", h_sprintf},
    {"libc", 0xD4F934A99406796Aull, "sscanf", h_sscanf},
    {"libc", 0x9979718662CD30F8ull, "strtol", h_strtol},
    {"libc", 0xCE57C41FC166C940ull, "_Stoul", h_strtoul},
    {"libc", 0x11CC2277AC093216ull, "_Stolx", h_stolx},
    {"libc", 0x9226525C859DF6F8ull, "strcpy", h_strcpy},
    {"libc", 0xEAC256896491BAA9ull, "strncpy", h_strncpy},
    {"libc", 0x3AF6F675224E02E1ull, "strcmp", h_strcmp},
    {"libc", 0x015EA2A4235AE11Cull, "strcasecmp", h_strcasecmp},
    {"libc", 0xA57BDB0DF721BBA9ull, "strncasecmp", h_strncasecmp},
    {"libc", 0x69EB328EB1D55B2Eull, "strncmp", h_strncmp},
    {"libc", 0xA1BE71016E259FFDull, "strchr", h_strchr},
    {"libc", 0xF720D63311057495ull, "strrchr", h_strrchr},
    {"libc", 0xBE28B014C68D6A60ull, "strstr", h_strstr},
    {"libc", 0xA15919F16F3F43C0ull, "strtok", h_strtok},
    {"libc", 0x83BCF3CCB0D81B0Dull, "strdup", h_strdup},
    {"libc", 0x2ECE2DCF38629AA4ull, "strcat", h_strcat},
    {"libc", 0x907838E6A3C2E9FDull, "strncat", h_strncat},
    {"libc", 0xAB417AC92FEB0A6Bull, "strcspn", h_strcspn},
    {"libc", 0x14CE4D3E72EA05CFull, "wcscpy", h_wcscpy},
    {"libc", 0xD27576D498D8087Full, "wcsncpy", h_wcsncpy},
    {"libc", 0x13CC02A1411B7F39ull, "wcsncmp", h_wcsncmp},
    {"libc", 0x610D276AFA7E6087ull, "puts", h_puts},
    {"libc", 0x00425D215653126Aull, "qsort", h_qsort},
    {"libc", 0x0B25ECDA5FF590D0ull, "_Iswctype", h_iswctype},
    {"libc", 0x72908E5D632085ADull, "rand", h_rand},
    {"libc", 0x54F6C9C130A0304Dull, "srand", h_srand},
    {"libc", 0xC0B9459301BD51C4ull, "time", h_time},

    {NULL, 0, NULL, NULL},
};

/* ---- exports that are data objects, not functions ------------------------ */

/* std::_Regex_traits<wchar_t>::_Names — libc NID 0xC6C44DEA0531FC31.
 *
 * Measured in this dump, not guessed. In sce_module/libc.prx the export is a
 * dynamic symbol of type STT_OBJECT and size 8, and its one relocation points at a
 * 256-byte table of sixteen 16-byte records
 *
 *     { const wchar_t *name; uint32_t len; uint16_t mask; uint16_t pad }
 *
 * terminated by a record whose name pointer is NULL. The guest walks it exactly
 * that way: 0x82af40 loads the slot, 0x82af47 loads the 8-byte object, and the
 * loop reads `0x8(%rax,%rdx,1)` as the length in characters and
 * `0xc(%rax,%rdx,1)` as the mask (guest 0x82af6c and 0x82b00b), comparing the
 * record's wide name against the string being classified. The fifteen names,
 * lengths and masks below are that table's contents; they are the standard
 * <regex> character-class names and their class bits, not game content. The
 * guest's wchar_t is 16 bits here, which is the width _Wctombx converts.
 *
 * Before this object was served, the slot held the 16-byte call thunk
 * `mov eax, tag ; jmp dispatcher`, so the second load read `b8 79 01 00 e9 ...` as
 * a pointer and the third load faulted (docs/BOOTLOG.md, 2026-12-06). */
static const char16_t kRxAlnum[] = u"alnum";
static const char16_t kRxAlpha[] = u"alpha";
static const char16_t kRxBlank[] = u"blank";
static const char16_t kRxCntrl[] = u"cntrl";
static const char16_t kRxD[] = u"d";
static const char16_t kRxDigit[] = u"digit";
static const char16_t kRxGraph[] = u"graph";
static const char16_t kRxLower[] = u"lower";
static const char16_t kRxPrint[] = u"print";
static const char16_t kRxPunct[] = u"punct";
static const char16_t kRxSpace[] = u"space";
static const char16_t kRxS[] = u"s";
static const char16_t kRxUpper[] = u"upper";
static const char16_t kRxW[] = u"w";
static const char16_t kRxXdigit[] = u"xdigit";

typedef struct {
    const char16_t *name;
    uint32_t len;
    uint16_t mask;
    uint16_t pad;
} p2_regex_class;

static const p2_regex_class kRegexClasses[] = {
    {kRxAlnum, 5, 0x0232, 0}, {kRxAlpha, 5, 0x0212, 0}, {kRxBlank, 5, 0x0544, 0},
    {kRxCntrl, 5, 0x0080, 0}, {kRxD, 1, 0x0020, 0},     {kRxDigit, 5, 0x0020, 0},
    {kRxGraph, 5, 0x023a, 0}, {kRxLower, 5, 0x0010, 0}, {kRxPrint, 5, 0x023f, 0},
    {kRxPunct, 5, 0x0008, 0}, {kRxSpace, 5, 0x0144, 0}, {kRxS, 1, 0x0144, 0},
    {kRxUpper, 5, 0x0002, 0}, {kRxW, 1, 0xffff, 0},     {kRxXdigit, 6, 0x0001, 0},
    {NULL, 0, 0, 0},
};

/* The exported object itself: eight bytes holding the table's address, which is
 * what the guest's first load reads. */
static const p2_regex_class *const kRegexNamesObject = kRegexClasses;

/* ---- the guest's libstdc++ RTTI and exception singletons ------------------ */
/*
 * Measured, not guessed: the loader reports its unbound data imports by name
 * (`[reloc] data import libc 0x<nid> (<stub>) is not implemented`), and every one of
 * their NIDs resolves in fpPS4's `ps4libdoc.pas` to a libstdc++ single-instance
 * object. They were all left holding the 16-byte call thunk
 * `mov eax, tag ; jmp dispatcher`, so a guest type_info object's vptr and a guest
 * `throw std::runtime_error(...)`'s vptr were code bytes read as a vtable. Measured
 * example: the type_info at 0x40c17e08 (the src_type of the __dynamic_cast at
 * 0x4033640b) held vptr 0x4154a710, and the eight qwords there are not code pointers.
 *
 * The Itanium C++ ABI is the same on both sides of this boundary, which is what the
 * exception path already relies on (ehexcept.c forwards `__cxa_throw` to the host's):
 * `__class_type_info`'s vtable layout, `type_info`'s two-word form and the standard
 * exception classes' member layout have been frozen since CXXABI 1.3. So the objects
 * the guest imports are served as the host's own, by taking each symbol's address.
 * A vtable slot receives the vtable *symbol* address: the guest's own code adds 16
 * for the address point, exactly as it would against libc.prx.
 *
 * Left as thunks on purpose (no evidence of their guest-side shape, so no guess):
 * `_ZSt4cout` and `_ZSt4cerr` (streams), `_Stderr` (a FILE* variable), `_ZSt4_Fpz`,
 * `_ZSt7_BADOFF` and libc's `Need_sceLibc`.
 */
extern char _ZTVN10__cxxabiv117__class_type_infoE[];
extern char _ZTVN10__cxxabiv120__si_class_type_infoE[];
extern char _ZTVN10__cxxabiv121__vmi_class_type_infoE[];
extern char _ZTISt9exception[];
extern char _ZTISt9bad_alloc[];
extern char _ZTISt8ios_base[];
extern char _ZTINSt8ios_base7failureE[];
extern char _ZTVSt9bad_alloc[];
extern char _ZTVSt13runtime_error[];
extern char _ZTVSt12system_error[];
extern char _ZTVNSt8ios_base7failureE[];

/* `_ZSt21_sceLibcClassicLocale` (libc NID 0x428A35EF9220FBF9, reference aerolib
 * `STUB("Qoo175Ig+-k", _ZSt21_sceLibcClassicLocale)`) stays a thunk on purpose.
 * (bb) served it as the host classic locale's `_Impl`; (cc) put a hardware read
 * watchpoint on the exported object and it never fired before the terminate, so
 * the guest never reads it and the bridge was unvalidated. Dropped. */
/* `_Stderr` (libc NID 0x1FC029ACA799B4D8, name from GPCS4
 * `SceModules/SceLibc/sce_libc_export.cpp:23` `{ 0x1FC029ACA799B4D8, "_Stderr" }`). The
 * symbol is the guest's `FILE *_Stderr` **variable**, not a function: the loader binds
 * the slot to the variable's address and the guest's own code loads the FILE* out of it
 * (`mov slot(%rip),%rax; mov (%rax),%rdi` before a stdio call). Left unbound, the slot
 * held the 16-byte call thunk, so a guest stdio call on stderr would hand the runtime a
 * pointer to code. It now holds the host's own stderr, which is the same stream the
 * port's stdio exports already write to, so a guest `fputs(s, _Stderr)` reaches this
 * process's stderr whichever of the two paths the guest takes. The variable is filled by
 * a constructor because `stderr` is not a constant initialiser.
 *
 * `Need_sceLibc` (0x3F7DF43F774517AF) stays a thunk: no reference gives the object's
 * shape or its expected value, and AGENTS.md forbids inventing one. */
static void *g_sce_stderr;
__attribute__((constructor)) static void p2_sce_stderr_init(void) { g_sce_stderr = stderr; }

const p2_hle_data_export p2_hle_libc_data[] = {
    {"libc", 0xC6C44DEA0531FC31ull, "_ZNSt13_Regex_traitsIwE6_NamesE", &kRegexNamesObject},
    {"libc", 0x1FC029ACA799B4D8ull, "_Stderr", &g_sce_stderr},
    /* RTTI descriptors: the three `__class_type_info` vtables a type_info object's
     * vptr names, and the four standard type_info singletons. */
    {"libc", 0x6F257E1569409C1Eull, "_ZTVN10__cxxabiv117__class_type_infoE",
     _ZTVN10__cxxabiv117__class_type_infoE},
    {"libc", 0xA59F565DC0A53CEFull, "_ZTVN10__cxxabiv120__si_class_type_infoE",
     _ZTVN10__cxxabiv120__si_class_type_infoE},
    {"libc", 0xF41C9131DA3BCB08ull, "_ZTVN10__cxxabiv121__vmi_class_type_infoE",
     _ZTVN10__cxxabiv121__vmi_class_type_infoE},
    {"libc", 0x9F6931F8E985522Bull, "_ZTISt9exception", _ZTISt9exception},
    {"libc", 0x0F01F781D6D87D9Aull, "_ZTISt9bad_alloc", _ZTISt9bad_alloc},
    {"libc", 0x0490A05BDFCEC4B0ull, "_ZTISt8ios_base", _ZTISt8ios_base},
    {"libc", 0xB010938C593B1A2Eull, "_ZTINSt8ios_base7failureE", _ZTINSt8ios_base7failureE},
    /* The standard exception classes' vtables, so a guest throw builds an object whose
     * what()/destructor slots are real code. */
    {"libc", 0x10C346E9C1E2B654ull, "_ZTVSt9bad_alloc", _ZTVSt9bad_alloc},
    {"libc", 0xFCBFBFF05D3E8017ull, "_ZTVSt13runtime_error", _ZTVSt13runtime_error},
    {"libc", 0x06AF26D383CDD73Cull, "_ZTVSt12system_error", _ZTVSt12system_error},
    {"libc", 0xC8B1391F7D39F00Aull, "_ZTVNSt8ios_base7failureE", _ZTVNSt8ios_base7failureE},
    {NULL, 0, NULL, NULL},
};

/* ---- exports whose result is a floating-point register --------------------- */

/* _Sin: NID 0x7025E353BD99D0EC. shadPS4's aerolib has the same NID as
 * STUB("cCXjU72Z0Ow", _Sin) - the name is the reference's, there is no body
 * upstream - and the guest calls it 129 times from guest 0x6e75c5 with no integer
 * argument while it fills a 129-entry table, i.e. the angle arrives in xmm0 and
 * the result leaves in xmm0. The truthful implementation is the double sine of
 * that argument. */
static p2_fp_bits h_sin_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                           uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    double x = 0.0;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    double y = sin(x);
    /* Gated evidence that the argument arrived and the result leaves in xmm0: the
     * guest calls this 129 times while filling its table, so the first three and a
     * count are enough to show the values are real. */
    const char *gate = getenv("P2_TRIE_DBG");
    static unsigned calls;
    if (gate && *gate && *gate != '0' && calls < 3)
        fprintf(stderr, "[gate] _Sin(%.9f rad) -> %.9f (xmm0)\n", x, y);
    calls++;
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

/* _FSin(float x) -> float, NID 0x66D8ECA64250FAFC: the guest calls it 440,031
 * times in a 40 s run (measured with P2_IMPORT_SUMMARY=1), and the argument arrives
 * in xmm0 like _Sin's. It is the float sine of that angle; answering 0 made every
 * angle in the guest's own maths zero, which is the kind of silent wrongness this
 * project does not accept. */
static p2_fp_bits h_fsin_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = sinf(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

/* expf(float x) -> float, NID 0xF33B2ED385CDB19E: eight calls in the same run, same
 * calling convention. */
static p2_fp_bits h_expf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = expf(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

/* exp2f(float x) -> float, NID 0xC2E010B7F8FEA78A: 112 calls in one run, every one
 * from 0x73c1cf, where the result is stored to +0x1c of the object the frame is building
 * after a single-float multiply -- an easing curve, not a random float. Named from
 * Sony's own libSceLibcInternal symbol table for that NID. */
static p2_fp_bits h_exp2f_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = exp2f(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

/* internal_powf(float base, float exponent) -> float, all in xmm0/xmm1.
 *
 * Named from the references rather than guessed: shadPS4's libSceLibcInternal
 * exports `internal_powf` with the symbol id that decodes to 0xD43D07D8A363B211
 * (base64(nid)[:11] is how LIB_FUNCTION spells the NID), and the guest calls it
 * 255 times from 0x6a9e60 with its arguments already in xmm0/xmm1 and a
 * vmulss feeding the exponent - i.e. a scalar float power. The truthful
 * implementation is the C library's powf of those two float arguments. */
static p2_fp_bits h_powf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float base = 0.0f, exponent = 0.0f;
    if (regs) {
        memcpy(&base, &regs->xmm[0], sizeof(base));
        memcpy(&exponent, &regs->xmm[1], sizeof(exponent));
    }
    float y = powf(base, exponent);
    const char *gate = getenv("P2_TRIE_DBG");
    static unsigned calls;
    if (gate && *gate && *gate != '0' && calls < 3)
        fprintf(stderr, "[gate] internal_powf(%.9g, %.9g) -> %.9g (xmm0)\n", (double)base,
                (double)exponent, (double)y);
    calls++;
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

/* internal_atan2f(float y, float x) -> float, both arguments in xmm0/xmm1 and the
 * result back in xmm0.
 *
 * Named from the references, not inferred from the call: shadPS4 exports
 * `internal_atan2f` from libSceLibcInternal under the symbol id `EH-x713A99c`,
 * which is base64 of the NID's eight big-endian bytes (see docs/MODULES.md for
 * why the id is big-endian and not the little-endian word the dump stores). The
 * guest calls it 38 times in a 25 s run, every one from guest `0x446481` inside
 * its 2D layout code, right after a `vmovss` of a float from a rectangle and
 * before the result is stored back into the same structure - so the two float
 * arguments are a scalar pair. The truthful implementation is the C library's
 * atan2f of them; no argument is reordered or reinterpreted. */
static p2_fp_bits h_atan2f_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float y = 0.0f, x = 0.0f;
    if (regs) {
        memcpy(&y, &regs->xmm[0], sizeof(y));
        memcpy(&x, &regs->xmm[1], sizeof(x));
    }
    float r = atan2f(y, x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

/* The scalar libm entry points this image imports. Measured: `tanf` is called 379
 * times in a 20 s run from guest 0x71aa70 and was answered 0, which silently made
 * every angle it touches zero - the same wrongness `_FSin` had before it was
 * served. The rest are imported and not yet reached; each is the C library's own
 * function of the SysV arguments in xmm0/xmm1, and `ldexp`/`ldexpf` take their
 * integer exponent in the first integer register, as SysV does. */
static p2_fp_bits h_tanf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = tanf(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

static p2_fp_bits h_acosf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = acosf(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

static p2_fp_bits h_asinf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float y = asinf(x);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &y, sizeof(y));
    return out;
}

static p2_fp_bits h_fmodf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f, y = 0.0f;
    if (regs) {
        memcpy(&x, &regs->xmm[0], sizeof(x));
        memcpy(&y, &regs->xmm[1], sizeof(y));
    }
    float r = fmodf(x, y);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

static p2_fp_bits h_fmod_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    double x = 0.0, y = 0.0;
    if (regs) {
        memcpy(&x, &regs->xmm[0], sizeof(x));
        memcpy(&y, &regs->xmm[1], sizeof(y));
    }
    double r = fmod(x, y);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

static p2_fp_bits h_pow_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                           uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    double x = 0.0, y = 0.0;
    if (regs) {
        memcpy(&x, &regs->xmm[0], sizeof(x));
        memcpy(&y, &regs->xmm[1], sizeof(y));
    }
    double r = pow(x, y);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

/* ldexp(double x, int exp): x in xmm0, the exponent in rdi. */
static p2_fp_bits h_ldexp_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    double x = 0.0;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    double r = ldexp(x, (int)a1);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

static p2_fp_bits h_ldexpf_fp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6, const p2_hle_fp_args *regs)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    float x = 0.0f;
    if (regs)
        memcpy(&x, &regs->xmm[0], sizeof(x));
    float r = ldexpf(x, (int)a1);
    p2_fp_bits out = {0, 0};
    memcpy(&out.f0, &r, sizeof(r));
    return out;
}

const p2_hle_fp_export p2_hle_libc_fp[] = {
    {"libc", 0x644E9134BF9E2DB9ull, "tanf", h_tanf_fp},
    {"libc", 0x408FF1D122FC8E1Cull, "acosf", h_acosf_fp},
    {"libc", 0x1995A317F6081459ull, "asinf", h_asinf_fp},
    {"libc", 0xF3C56FFC0CC7563Full, "fmodf", h_fmodf_fp},
    {"libc", 0xA4AC2C96C3149929ull, "fmod", h_fmod_fp},
    {"libc", 0xF4B0A3A56C90E597ull, "pow", h_pow_fp},
    {"libc", 0x26BC0520CCCA36BDull, "ldexp", h_ldexp_fp},
    {"libc", 0x927D32898784C600ull, "ldexpf", h_ldexpf_fp},
    {"libc", 0x7025E353BD99D0ECull, "_Sin", h_sin_fp},
    {"libc", 0x66D8ECA64250FAFCull, "_FSin", h_fsin_fp},
    {"libc", 0xF33B2ED385CDB19Eull, "expf", h_expf_fp},
    {"libc", 0xC2E010B7F8FEA78Aull, "exp2f", h_exp2f_fp},
    {"libc", 0xD43D07D8A363B211ull, "internal_powf", h_powf_fp},
    {"libc", 0x107FF1EF5DC0F7D7ull, "internal_atan2f", h_atan2f_fp},
    {NULL, 0, NULL, NULL},
};
