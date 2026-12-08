/* libSceFios2: the file layer the engine's asset loader reads through.
 *
 * The game reaches its data as guest paths under /app0, which is the game folder
 * on this host, so every implementation here is a pass-through onto the file the
 * path names — not a PS4 filesystem. /app0/game_data/main.rsb is a single 2.15 GiB
 * PopCap RSB read by offset, so handles have to be 64-bit clean and reads have to
 * be able to sit anywhere in the file.
 *
 * Observed calls (2026-12-04, docs/BOOTLOG.md):
 *   guest 0x5eef06  sceFiosInitialize(params)          — once, before any file call
 *   guest 0x5ef15c  sceFiosFileGetSizeSync(0, path)    — 4x, then the RSB parsed
 *   guest 0x5ee7d0  sceFiosFHOpen(0, &fh, path, params) followed immediately by
 *                   sceFiosOpGetError(op) on the returned handle
 *   guest 0x5eebab  sceFiosFHRead(0, fh, buffer, size) followed by
 *                   sceFiosOpGetError(op)
 * The engine therefore drives the asynchronous API. This port completes every
 * operation eagerly, so an op handle names a finished operation that already holds
 * its error and its byte count; sceFiosOpWait returns it at once and
 * sceFiosOpIsDone is 1. That keeps the guest's own protocol intact without a
 * worker thread, which is what M2's exit criterion needs.
 *
 * Error convention: a Fios2 export returns a negative SceFiosError on failure and
 * the callers branch on the sign (`test eax,eax; js` at guest 0x5ee7e1). The exact
 * ORBIS_FIOS_ERROR_* value is not observable from this dump, so -1 is used and
 * documented as such rather than presented as the real code.
 */
#include "boot/boot.h"
#include "runtime/modules.h"
#include "runtime/runtime.h"
#include <sys/syscall.h>
#include <unistd.h>

static int rsb_trace_on(void);
static double rsb_now_ms(void);

/* Which thread issued a file call, and the guest address it will return to: the loader's
 * reads stop dead after 483 of them, so the thread id and the return address name the code
 * that stopped asking (2026-12-07, ec/ed). Bounded so a long run stays readable. */
extern uint64_t p2_guest_active_caller(void);

static void fios_note_thread(const char *what)
{
    static unsigned shown;
    if (!rsb_trace_on() || shown >= 120)
        return;
    shown++;
    fprintf(stderr, "[rsb] %10.3f ms tid %ld %s from guest 0x%llx\n", rsb_now_ms(),
            (long)syscall(SYS_gettid), what, (unsigned long long)p2_guest_active_caller());
}


#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define P2_FIOS_MAX_FH 8
#define P2_FIOS_READS 12 /* how many read sizes to trace */
static unsigned g_fios_reads;
#define P2_FIOS_MAX_OPS 256
#define P2_FIOS_ERROR ((uint64_t)-1) /* negative, which is all the callers test */

typedef struct {
    FILE *file;
    uint64_t size;
    int used;
    int is_rsb; /* the guest path named main.rsb: P2_RSB_TRACE reports its I/O */
} p2_fios_fh;

/* A finished operation: its error and the bytes it moved. */
typedef struct {
    int64_t error;
    uint64_t count;
    int used;
} p2_fios_op;

static p2_fios_fh g_fh[P2_FIOS_MAX_FH];
static p2_fios_op g_op[P2_FIOS_MAX_OPS];
static unsigned g_fios_reports;

/* A capped argument trace: the first calls are what a port needs to look at. */
static void fios_note(const char *what, uint64_t a, uint64_t b, uint64_t c)
{
    /* P2_FIOS_LOG=1 lifts the 20-line cap and prints the guest string an argument
     * points at, which is what names the archive path the engine asked for. */
    const char *all = getenv("P2_FIOS_LOG");
    static unsigned logged;
    if (all && *all && *all != '0') {
        if (logged >= 400 || !p2_hle_guest_pointer(a, 1))
            return;
        logged++;
        fprintf(stderr, "[fios] %s(\"%s\", 0x%llx, 0x%llx)\n", what, (const char *)(uintptr_t)a,
                (unsigned long long)b, (unsigned long long)c);
        return;
    }
    if (g_fios_reports >= 20)
        return;
    g_fios_reports++;
    fprintf(stderr, "[hle] %s(0x%llx, 0x%llx, 0x%llx)\n", what, (unsigned long long)a,
            (unsigned long long)b, (unsigned long long)c);
}

/* P2_FIOS_BT=n: for the first n opens, print the guest frame-pointer chain. The
 * import trace names the one return address the dispatcher can see; this walks the
 * rest of the chain, which is how the engine's archive path was named from the run
 * rather than guessed from the image (docs/BOOTLOG.md, 2026-12-05 (s)). */
static unsigned g_bt_reports;
static void guest_backtrace(const char *what, const char *guest_path)
{
    const char *want = getenv("P2_FIOS_BT");
    unsigned cap = (want && want[0]) ? (unsigned)strtoul(want, NULL, 0) : 0;
    if (g_bt_reports >= cap)
        return;
    g_bt_reports++;
    uint64_t rbp = p2_guest_last_rbp();
    fprintf(stderr, "[fios] bt for %s \"%s\" (rbp 0x%llx):\n", what, guest_path,
            (unsigned long long)rbp);
    for (unsigned i = 0; i < 16 && rbp; i++) {
        if (!p2_hle_guest_pointer(rbp, 16))
            break;
        uint64_t next = *(const uint64_t *)(uintptr_t)rbp;
        uint64_t ret = *(const uint64_t *)(uintptr_t)(rbp + 8);
        fprintf(stderr, "[fios]   frame %u rbp 0x%llx return 0x%llx\n", i,
                (unsigned long long)rbp, (unsigned long long)ret);
        if (next <= rbp)
            break;
        rbp = next;
    }
    /* The engine's stream registry: 0x40d1d5a8 holds the object that
     * 0x40475ad0 looks a name up in, and its +0x8f0 field is the
     * ResStreamsManager. Printing both says whether the archive index exists at
     * all, which is the difference between "the load failed" and "nothing was
     * ever mounted" (docs/BOOTLOG.md, 2026-12-05 (s)). */
    if (p2_hle_guest_pointer(0x40d1d5a8ULL, 8)) {
        uint64_t reg = *(const uint64_t *)(uintptr_t)0x40d1d5a8ULL;
        fprintf(stderr, "[fios]   registry *0x40d1d5a8 = 0x%llx\n", (unsigned long long)reg);
        if (reg && p2_hle_guest_pointer(reg + 0x8f0, 8)) {
            uint64_t rsm = *(const uint64_t *)(uintptr_t)(reg + 0x8f0);
            fprintf(stderr, "[fios]   ResStreamsManager [0x%llx+0x8f0] = 0x%llx\n",
                    (unsigned long long)reg, (unsigned long long)rsm);
            if (rsm && p2_hle_guest_pointer(rsm, 0x40)) {
                const uint64_t *q = (const uint64_t *)(uintptr_t)rsm;
                fprintf(stderr, "[fios]   rsm[0..7] = %llx %llx %llx %llx %llx %llx %llx %llx\n",
                        (unsigned long long)q[0], (unsigned long long)q[1],
                        (unsigned long long)q[2], (unsigned long long)q[3],
                        (unsigned long long)q[4], (unsigned long long)q[5],
                        (unsigned long long)q[6], (unsigned long long)q[7]);
            }
        }
    }
}

/* Copies a guest C string. Returns 0 when the argument is not a guest string, which
 * is how a register leftover arrives here: the constructor walk calls imports with
 * whatever the previous call left in the registers (docs/MODULES.md). */
static int guest_string(uint64_t addr, char *out, size_t out_len)
{
    if (!addr || !out || out_len == 0 || !p2_hle_guest_pointer(addr, 1))
        return 0;
    const char *s = (const char *)(uintptr_t)addr;
    size_t i = 0;
    for (; i + 1 < out_len; i++) {
        out[i] = s[i];
        if (s[i] == '\0')
            return 1;
    }
    out[out_len - 1] = '\0';
    return 1;
}

/* The data path trace: which guest paths the engine opens and what it reads from
 * them, capped so a run's log stays readable. P2_FIOS_TRACE=0 silences it. */
static unsigned g_fios_io;
static unsigned g_fios_params_dumps;

static void fios_io(const char *fmt, ...)
{
    static int enabled = -1;
    static unsigned cap = 400;
    if (enabled < 0) {
        const char *v = getenv("P2_FIOS_TRACE");
        /* Off unless asked for: a default run is silent, which is what the docs
         * in BOOTLOG/README are checked against. P2_FIOS_TRACE=0 also silences, and a
         * value above 1 is the line cap (a run that parses the archive needs more than
         * 400 lines to reach the reads that matter). */
        enabled = v && v[0] && v[0] != '0';
        unsigned long want = v ? strtoul(v, NULL, 0) : 0;
        if (want > 1)
            cap = (unsigned)want;
    }
    if (!enabled || g_fios_io >= cap)
        return;
    g_fios_io++;
    va_list ap;
    va_start(ap, fmt);
    fputs("[fios] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* Resolves a guest path under /app0 to the host file it names. */
static int resolve(const char *guest_path, char *out, size_t out_len)
{
    if (p2_runtime_resolve_global(guest_path, out, out_len) != NULL)
        return 1;
    fios_io("no host file for guest path \"%s\"", guest_path);
    return 0;
}

/* The handle table is shared: the engine opens and closes files from the AK IO
 * thread while the loader walks assets on the main thread (docs/BOOTLOG.md,
 * 2026-12-05 (p): a close racing a close aborted in glibc's tcache). Every touch of
 * a handle or its FILE* holds this lock, including the file I/O, so a handle cannot
 * be closed underneath a read. */
static pthread_mutex_t g_fh_lock = PTHREAD_MUTEX_INITIALIZER;

static p2_fios_fh *fh_of(uint64_t handle)
{
    if (handle == 0 || handle > P2_FIOS_MAX_FH)
        return NULL;
    p2_fios_fh *h = &g_fh[handle - 1];
    if (!h->used)
        return NULL;
    return h;
}

static uint64_t take_handle(FILE *f, uint64_t size)
{
    for (unsigned i = 0; i < P2_FIOS_MAX_FH; i++) {
        if (g_fh[i].used)
            continue;
        g_fh[i].file = f;
        g_fh[i].size = size;
        g_fh[i].used = 1;
        return (uint64_t)i + 1;
    }
    return 0;
}


/* Operation handles are shared the same way: the loader hands an op to another
 * thread and reads its error there. */
static pthread_mutex_t g_op_lock = PTHREAD_MUTEX_INITIALIZER;

/* Records a finished operation and returns its handle. Handles stay below 2^31
 * because the guest stores them in a 32-bit field (guest 0x5ee7d5). */
/* Operation-slot accounting: a full table makes op_finish answer 0, which the guest reads as
 * "this read failed" - a loader that stops with no error message looks exactly like that, so
 * the high-water mark and any exhausted slot are reported (2026-12-07, ed). */
static unsigned g_op_high, g_op_made, g_op_fail;

static uint64_t op_finish(int64_t error, uint64_t count)
{
    pthread_mutex_lock(&g_op_lock);
    for (unsigned i = 0; i < P2_FIOS_MAX_OPS; i++) {
        if (g_op[i].used)
            continue;
        g_op[i].error = error;
        g_op[i].count = count;
        g_op[i].used = 1;
        g_op_made++;
        if (i + 1 > g_op_high)
            g_op_high = i + 1;
        pthread_mutex_unlock(&g_op_lock);
        return (uint64_t)i + 1;
    }
    g_op_fail++;
    if (g_op_fail <= 4)
        fprintf(stderr, "[fios] op table exhausted: made %u, high-water %u of %u\n", g_op_made,
                g_op_high, (unsigned)P2_FIOS_MAX_OPS);
    pthread_mutex_unlock(&g_op_lock);
    return 0;
}

static int host_size(const char *host_path, uint64_t *out)
{
    struct stat st;
    if (stat(host_path, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    *out = (uint64_t)st.st_size;
    return 1;
}

static uint64_t h_fios_initialize(uint64_t params, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    /* The params block describes the Fios2 scheduler and its mount points. This port
     * does not run that scheduler — paths resolve straight to the game folder — so
     * the block is only checked for being guest memory. */
    fios_note("sceFiosInitialize(params)", params, 0, 0);
    if (!p2_hle_guest_pointer(params, 0x98))
        return P2_FIOS_ERROR;
    /* What the engine asks Fios to mount: the block is the only place a mount table
     * can come from, and this port has no scheduler to install it in yet. The dump is
     * how the fields are established rather than assumed (docs/MODULES.md). */
    {
        const char *trace = getenv("P2_FIOS_TRACE");
        int on = trace && trace[0] && trace[0] != '0';
        if (on && g_fios_params_dumps < 1) {
        g_fios_params_dumps++;
        const uint32_t *w = (const uint32_t *)(uintptr_t)params;
        fprintf(stderr, "[fios] params at 0x%llx:", (unsigned long long)params);
        for (unsigned i = 0; i < 0x98 / 4; i++)
            fprintf(stderr, "%s%08x", (i % 8) ? " " : "\n[fios]  ", w[i]);
        fputc('\n', stderr);
        for (unsigned i = 0; i < 0x98 / 4; i++) {
            uint64_t v = (uint64_t)w[i];
            if (!v || !p2_hle_guest_pointer(v, 1))
                continue;
            const char *s = (const char *)(uintptr_t)v;
            if (s[0] >= 0x20 && s[0] < 0x7f)
                fprintf(stderr, "[fios]  params[0x%02x] -> \"%.64s\"\n", i * 4, s);
        }
        }
    }
    return 0;
}

static uint64_t h_fios_file_get_size_sync(uint64_t attr, uint64_t path, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)attr; (void)c; (void)d; (void)e; (void)f;
    char guest[P2_PATH_MAX], host[P2_PATH_MAX];
    if (!guest_string(path, guest, sizeof(guest))) {
        fios_io("file size: path 0x%llx is not a guest string", (unsigned long long)path);
        return P2_FIOS_ERROR;
    }
    if (!resolve(guest, host, sizeof(host)))
        return P2_FIOS_ERROR;
    uint64_t size;
    if (!host_size(host, &size)) {
        fios_io("file size of \"%s\" (\"%s\"): not a readable regular file", guest, host);
        guest_backtrace("size", guest);
        return P2_FIOS_ERROR;
    }
    fios_note("sceFiosFileGetSizeSync", path, size, 0);
    return size;
}

static uint64_t h_fios_file_exists_sync(uint64_t attr, uint64_t path, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)attr; (void)c; (void)d; (void)e; (void)f;
    char guest[P2_PATH_MAX], host[P2_PATH_MAX];
    if (!guest_string(path, guest, sizeof(guest)) || !resolve(guest, host, sizeof(host)))
        return 0;
    struct stat st;
    return stat(host, &st) == 0 ? 1 : 0;
}

/* Defined with the payload tracker below; the open wants it too. */
static int archive_dbg_on(void);

/* Opens the host file a guest path names. Returns the Fios2 handle or 0. */
static uint64_t open_guest_file(uint64_t path, uint64_t out_fh)
{
    char guest[P2_PATH_MAX], host[P2_PATH_MAX];
    if (!guest_string(path, guest, sizeof(guest)) || !resolve(guest, host, sizeof(host)))
        return 0;
    if (!p2_hle_guest_writable(out_fh, sizeof(uint64_t))) {
        fios_io("open \"%s\": out handle 0x%llx is not writable", guest,
                (unsigned long long)out_fh);
        return 0;
    }
    FILE *file = fopen(host, "rb");
    if (!file) {
        fios_io("open \"%s\" failed", host);
        return 0;
    }
    fios_io("open \"%s\" as \"%s\"", guest, host);
    guest_backtrace("open", guest);
    uint64_t size = 0;
    host_size(host, &size);
    pthread_mutex_lock(&g_fh_lock);
    uint64_t handle = take_handle(file, size);
    if (handle != 0) {
        *(uint64_t *)(uintptr_t)out_fh = handle;
        g_fh[handle - 1].is_rsb = strstr(guest, "main.rsb") != NULL;
    }
    if (handle != 0 && archive_dbg_on() && strstr(guest, "main.rsb"))
        fprintf(stderr, "[archive] sceFiosFHOpen \"%s\" -> fh %llu, size 0x%llx\n", guest,
                (unsigned long long)handle, (unsigned long long)size);
    pthread_mutex_unlock(&g_fh_lock);
    if (handle == 0) {
        fclose(file);
        return 0;
    }
    return handle;
}

/* sceFiosFHOpenSync(attr, SceFiosFH *out, const char *path, const SceFiosOpenParams *) */
static uint64_t h_fios_fh_open_sync(uint64_t attr, uint64_t out_fh, uint64_t path, uint64_t params,
                                    uint64_t e, uint64_t f)
{
    (void)attr; (void)params; (void)e; (void)f;
    fios_note_thread("sceFiosFHOpenSync");
    uint64_t handle = open_guest_file(path, out_fh);
    if (handle == 0)
        return P2_FIOS_ERROR;
    fios_note("sceFiosFHOpenSync", path, handle, 0);
    return 0;
}

/* sceFiosFHOpen(attr, SceFiosFH *out, const char *path, const SceFiosOpenParams *) -> Op */
static uint64_t h_fios_fh_open(uint64_t attr, uint64_t out_fh, uint64_t path, uint64_t params,
                               uint64_t e, uint64_t f)
{
    (void)attr; (void)params; (void)e; (void)f;
    uint64_t handle = open_guest_file(path, out_fh);
    if (handle == 0) {
        fios_note("sceFiosFHOpen -> error", path, 0, 0);
        return op_finish(-1, 0);
    }
    fios_note("sceFiosFHOpen", path, handle, 0);
    return op_finish(0, 0);
}

static uint64_t h_fios_fh_close_sync(uint64_t attr, uint64_t fh, uint64_t c, uint64_t d, uint64_t e,
                                     uint64_t f)
{
    (void)attr; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    fclose(h->file);
    h->file = NULL;
    h->used = 0;
    pthread_mutex_unlock(&g_fh_lock);
    return 0;
}

static uint64_t h_fios_fh_close(uint64_t attr, uint64_t fh, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)attr; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        pthread_mutex_unlock(&g_fh_lock);
        return op_finish(-1, 0);
    }
    fclose(h->file);
    h->file = NULL;
    h->used = 0;
    pthread_mutex_unlock(&g_fh_lock);
    return op_finish(0, 0);
}

/* P2_TRIE_DBG=1: the proof line for the manifest group. The engine resolves
 * properties\resources.rton through main.rsb by seeking to the group's payload
 * offset and reading its whole group; when that exact seek/read pair is served
 * the run says so, naming the group and the archive offset, so the claim does
 * not rest on the file being absent from disk. */
static int g_archive_dbg = -1;
static int archive_dbg_on(void)
{
    if (g_archive_dbg < 0) {
        const char *e = getenv("P2_TRIE_DBG");
        g_archive_dbg = e && *e && *e != '0';
    }
    return g_archive_dbg;
}
#define P2_GROUP492_OFFSET 0x8981a000ull
#define P2_GROUP492_SIZE 0x629000ull
static uint64_t g_payload_seek_fh;
static int g_payload_seek_pending;

/* P2_RSB_TRACE=1: every seek and read on a main.rsb handle, with its offset and
 * size. This is the proof switch for M2's exit criterion - "the game opens and
 * fully reads /app0/game_data/main.rsb, loads its first RSB group" - because the
 * group loads are the guest's own seek/read pairs and the trace names each one.
 * Off by default: a run that parses the archive prints a handful of lines. */
/* Milliseconds on the monotonic clock, for the timed read trace: a load that plateaus and a
 * load that stalls look identical without one. */
static double rsb_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int rsb_trace_on(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("P2_RSB_TRACE");
        enabled = e && *e && *e != '0';
    }
    return enabled;
}

/* P2_FIOS_READ_BT=n: print the guest frame-pointer chain for the first n reads, and for the
 * first few reads past 100 MB. The last chain is the loader state machine that stopped asking for
 * data, which is the only way to name the condition that ends the load from the run itself. */
static void fios_read_bt(long nread, unsigned long long nbytes)
{
    const uint64_t rbp0 = p2_guest_last_rbp();
    fprintf(stderr, "[fios] bt read #%ld at 0x%llx byte(s), rbp 0x%llx:\n", nread, nbytes,
            (unsigned long long)rbp0);
    uint64_t rbp = rbp0;
    for (unsigned i = 0; i < 20 && rbp; i++) {
        if (!p2_hle_guest_pointer(rbp, 16))
            break;
        const uint64_t next = *(const uint64_t *)(uintptr_t)rbp;
        const uint64_t ret = *(const uint64_t *)(uintptr_t)(rbp + 8);
        fprintf(stderr, "[fios]   frame %u rbp 0x%llx return 0x%llx\n", i,
                (unsigned long long)rbp, (unsigned long long)ret);
        if (next <= rbp)
            break;
        rbp = next;
    }
}

/* Reads into a guest buffer; returns the byte count or a negative error. */
static int64_t read_into(uint64_t fh, uint64_t buffer, uint64_t size)
{
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        fios_io("read fh %llu: no such open handle (want 0x%llx)", (unsigned long long)fh,
                (unsigned long long)size);
        pthread_mutex_unlock(&g_fh_lock);
        return -1;
    }
    if (size == 0) {
        pthread_mutex_unlock(&g_fh_lock);
        return 0;
    }
    if (!p2_hle_guest_writable(buffer, size)) {
        fios_io("read fh %llu: buffer 0x%llx is not writable for 0x%llx byte(s)",
                (unsigned long long)fh, (unsigned long long)buffer, (unsigned long long)size);
        pthread_mutex_unlock(&g_fh_lock);
        return -1;
    }
    int64_t got = (int64_t)fread((void *)(uintptr_t)buffer, 1, (size_t)size, h->file);
    /* P2_FIOS_TOTAL=1: the loader opens /app0/game_data/main.rsb and reads it through this
     * path, so the running total says whether the load is progressing or has stopped, which
     * counters derived from draw traffic cannot. */
    {
        static long total_gate = -1;
        if (total_gate == -1) {
            const char *e = getenv("P2_FIOS_TOTAL");
            total_gate = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (total_gate && got > 0) {
            static long reads;
            static long long bytes;
            reads++;
            bytes += got;
            {
                static long bt_cap = -2;
                static long bt_n, bt_late;
                if (bt_cap == -2) {
                    const char *e = getenv("P2_FIOS_READ_BT");
                    bt_cap = (e && e[0]) ? strtol(e, NULL, 0) : 0;
                }
                if (bt_cap > 0 &&
                    (bt_n < bt_cap || (bytes > 0x12000000LL && bt_late < 6))) {
                    if (bt_n < bt_cap)
                        bt_n++;
                    else
                        bt_late++;
                    fios_read_bt(reads, (unsigned long long)bytes);
                }
            }
            /* Also print once the run is past 100 MB: a fixed "% 64" cadence hides the tail, which
             * is how a 307 MiB load was recorded here as 117 MB (docs/BOOTLOG.md, 2026-12-08). */
            if (reads == 1 || reads % 64 == 0 || (bytes > 100000000LL && reads % 4 == 0))
                fprintf(stderr,
                        "[fios] %ld read(s), 0x%llx byte(s) so far, last 0x%llx, host tid %ld\n",
                        reads, (unsigned long long)bytes, (unsigned long long)got,
                        (long)syscall(SYS_gettid));
        }
    }
    if (rsb_trace_on() && h->is_rsb) {
        off_t at = ftello(h->file);
        fprintf(stderr, "[rsb] %10.3f ms fh %llu read 0x%llx byte(s) at 0x%llx, got 0x%llx\n",
                rsb_now_ms(), (unsigned long long)fh, (unsigned long long)size,
                (unsigned long long)(at >= (off_t)got ? (uint64_t)at - (uint64_t)got : 0u),
                (unsigned long long)got);
    }
    if (g_payload_seek_pending && fh == g_payload_seek_fh && size == P2_GROUP492_SIZE &&
        got == (int64_t)P2_GROUP492_SIZE) {
        g_payload_seek_pending = 0;
        fprintf(stderr,
                "[archive] properties\\resources.rton resolved through main.rsb: group index 492 "
                "(__MANIFESTGROUP__), payload offset 0x%llx, size 0x%llx, read 0x%llx byte(s) "
                "on fh %llu\n",
                (unsigned long long)P2_GROUP492_OFFSET, (unsigned long long)P2_GROUP492_SIZE,
                (unsigned long long)got, (unsigned long long)fh);
    }
    fios_io("read fh %llu want 0x%llx got 0x%llx (at 0x%llx)", (unsigned long long)fh,
            (unsigned long long)size, (unsigned long long)got,
            (unsigned long long)ftello(h->file));
    pthread_mutex_unlock(&g_fh_lock);
    return got;
}

/* sceFiosFHReadSync(attr, fh, void *buffer, size_t size) -> bytes read */
static uint64_t h_fios_fh_read_sync(uint64_t attr, uint64_t fh, uint64_t buffer, uint64_t size,
                                    uint64_t e, uint64_t f)
{
    (void)attr; (void)e; (void)f;
    fios_note_thread("sceFiosFHRead");
    int64_t got = read_into(fh, buffer, size);
    if (got < 0)
        return P2_FIOS_ERROR;
    if (g_fios_reads++ < P2_FIOS_READS)
        fios_note("sceFiosFHReadSync(fh, want, got)", fh, size, (uint64_t)got);
    return (uint64_t)got;
}

/* sceFiosFHRead(attr, fh, void *buffer, size_t size) -> Op */
static uint64_t h_fios_fh_read(uint64_t attr, uint64_t fh, uint64_t buffer, uint64_t size,
                               uint64_t e, uint64_t f)
{
    (void)attr; (void)e; (void)f;
    fios_note_thread("sceFiosFHRead");
    int64_t got = read_into(fh, buffer, size);
    if (got < 0)
        return op_finish(-1, 0);
    if (g_fios_reads++ < P2_FIOS_READS)
        fios_note("sceFiosFHRead(fh, want, got)", fh, size, (uint64_t)got);
    return op_finish(0, (uint64_t)got);
}

/* sceFiosFHPreadSync(attr, fh, void *buffer, size_t size, int64_t offset) */
static uint64_t h_fios_fh_pread_sync(uint64_t attr, uint64_t fh, uint64_t buffer, uint64_t size,
                                     uint64_t offset, uint64_t f)
{
    (void)attr; (void)f;
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    if (size == 0) {
        pthread_mutex_unlock(&g_fh_lock);
        return 0;
    }
    if (!p2_hle_guest_writable(buffer, size)) {
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    if (fseeko(h->file, (off_t)offset, SEEK_SET) != 0) {
        fios_io("pread fh %llu: seek to 0x%llx failed", (unsigned long long)fh,
                (unsigned long long)offset);
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    uint64_t got = (uint64_t)fread((void *)(uintptr_t)buffer, 1, (size_t)size, h->file);
    fios_io("pread fh %llu at 0x%llx want 0x%llx got 0x%llx", (unsigned long long)fh,
            (unsigned long long)offset, (unsigned long long)size, (unsigned long long)got);
    pthread_mutex_unlock(&g_fh_lock);
    return got;
}

/* sceFiosFHTell(fh) -> current offset. The FH calls of this guest take the
 * handle in rdi and no attribute block: 0x5eeb1a loads *(u32*)(stream+0x24) into
 * edi and the offset into esi before calling seek, and reads follow the same
 * shape. */
static uint64_t h_fios_fh_tell(uint64_t fh, uint64_t c, uint64_t d, uint64_t e, uint64_t f,
                               uint64_t g)
{
    (void)c; (void)d; (void)e; (void)f; (void)g;
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    off_t at = ftello(h->file);
    pthread_mutex_unlock(&g_fh_lock);
    if (at < 0)
        return P2_FIOS_ERROR;
    return (uint64_t)at;
}

/* sceFiosFHSeek(fh, int64_t offset, int whence) -> new offset */
static uint64_t h_fios_fh_seek(uint64_t fh, uint64_t offset, uint64_t whence, uint64_t d,
                               uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_fh_lock);
    p2_fios_fh *h = fh_of(fh);
    if (!h) {
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    if (fseeko(h->file, (off_t)(int64_t)offset, (int)whence) != 0) {
        fios_io("seek fh %llu: 0x%llx (whence %llu) failed", (unsigned long long)fh,
                (unsigned long long)offset, (unsigned long long)whence);
        pthread_mutex_unlock(&g_fh_lock);
        return P2_FIOS_ERROR;
    }
    off_t at = ftello(h->file);
    if (at >= 0 && (uint64_t)at == P2_GROUP492_OFFSET && whence == 0 && archive_dbg_on()) {
        g_payload_seek_fh = fh;
        g_payload_seek_pending = 1;
    }
    if (at >= 0)
        fios_io("seek fh %llu to 0x%llx (whence %llu) -> 0x%llx", (unsigned long long)fh,
                (unsigned long long)offset, (unsigned long long)whence, (unsigned long long)at);
    if (at >= 0 && rsb_trace_on() && h->is_rsb)
        fprintf(stderr, "[rsb] %10.3f ms fh %llu seek 0x%llx (whence %llu) -> 0x%llx\n", rsb_now_ms(),
                (unsigned long long)fh, (unsigned long long)offset, (unsigned long long)whence,
                (unsigned long long)at);
    pthread_mutex_unlock(&g_fh_lock);
    if (at < 0)
        return P2_FIOS_ERROR;
    return (uint64_t)at;
}

/* sceFiosFileReadSync(attr, const char *path, void *buffer, int64_t offset, size_t size) */
static uint64_t h_fios_file_read_sync(uint64_t attr, uint64_t path, uint64_t buffer, uint64_t offset,
                                      uint64_t size, uint64_t f)
{
    (void)attr; (void)f;
    char guest[P2_PATH_MAX], host[P2_PATH_MAX];
    if (!guest_string(path, guest, sizeof(guest)) || !resolve(guest, host, sizeof(host)))
        return P2_FIOS_ERROR;
    if (size == 0)
        return 0;
    if (!p2_hle_guest_writable(buffer, size))
        return P2_FIOS_ERROR;
    FILE *file = fopen(host, "rb");
    if (!file)
        return P2_FIOS_ERROR;
    if (fseeko(file, (off_t)offset, SEEK_SET) != 0) {
        fclose(file);
        return P2_FIOS_ERROR;
    }
    size_t got = fread((void *)(uintptr_t)buffer, 1, (size_t)size, file);
    fclose(file);
    fios_io("file read \"%s\" at 0x%llx want 0x%llx got 0x%llx", guest,
            (unsigned long long)offset, (unsigned long long)size, (unsigned long long)got);
    return (uint64_t)got;
}

/* sceFiosOpGetError(Op) -> int SceFiosError */
static uint64_t h_fios_op_get_error(uint64_t op, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (op == 0 || op > P2_FIOS_MAX_OPS)
        return P2_FIOS_ERROR;
    pthread_mutex_lock(&g_op_lock);
    int64_t error = g_op[op - 1].used ? g_op[op - 1].error : (int64_t)P2_FIOS_ERROR;
    pthread_mutex_unlock(&g_op_lock);
    return (uint64_t)error;
}

/* sceFiosOpGetActualCount(Op) -> bytes the operation moved */
static uint64_t h_fios_op_get_actual_count(uint64_t op, uint64_t b, uint64_t c, uint64_t d,
                                           uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (op == 0 || op > P2_FIOS_MAX_OPS)
        return 0;
    pthread_mutex_lock(&g_op_lock);
    uint64_t count = g_op[op - 1].used ? g_op[op - 1].count : 0;
    pthread_mutex_unlock(&g_op_lock);
    return count;
}

/* sceFiosOpWait(Op) -> Op; every operation is already finished here. */
static uint64_t h_fios_op_wait(uint64_t op, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return op;
}

static uint64_t h_fios_op_is_done(uint64_t op, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return (op != 0 && op <= P2_FIOS_MAX_OPS && g_op[op - 1].used) ? 1 : 0;
}

static uint64_t h_fios_op_delete(uint64_t op, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (op == 0 || op > P2_FIOS_MAX_OPS)
        return P2_FIOS_ERROR;
    pthread_mutex_lock(&g_op_lock);
    int used = g_op[op - 1].used;
    if (used)
        memset(&g_op[op - 1], 0, sizeof(g_op[0]));
    pthread_mutex_unlock(&g_op_lock);
    return used ? 0 : P2_FIOS_ERROR;
}

const p2_hle_export p2_hle_fios2[] = {
    {"libSceFios2", 0xC00299FDD7ADFB2Aull, "sceFiosInitialize", h_fios_initialize},
    {"libSceFios2", 0xCC5F3F091BD15E73ull, "sceFiosFileGetSizeSync", h_fios_file_get_size_sync},
    {"libSceFios2", 0x3703873113363E9Cull, "sceFiosFileExistsSync", h_fios_file_exists_sync},
    {"libSceFios2", 0x6F8E1A9D5D83ECADull, "sceFiosFHOpenSync", h_fios_fh_open_sync},
    {"libSceFios2", 0x00EBA3486A94FA6Bull, "sceFiosFHCloseSync", h_fios_fh_close_sync},
    {"libSceFios2", 0x067D991786637AE4ull, "sceFiosFHReadSync", h_fios_fh_read_sync},
    {"libSceFios2", 0xDA6F7E3A9728FE19ull, "sceFiosFHPreadSync", h_fios_fh_pread_sync},
    {"libSceFios2", 0x32B445ADD829B31Full, "sceFiosFHTell", h_fios_fh_tell},
    {"libSceFios2", 0xC5179279BC0A0290ull, "sceFiosFHSeek", h_fios_fh_seek},
    {"libSceFios2", 0x9153314A2603EAD7ull, "sceFiosFileReadSync", h_fios_file_read_sync},
    {"libSceFios2", 0x7ABE93910154BE9Dull, "sceFiosFHOpen", h_fios_fh_open},
    {"libSceFios2", 0x720FD5A0FA9962CBull, "sceFiosFHRead", h_fios_fh_read},
    {"libSceFios2", 0xE6C60D04D2BE5B78ull, "sceFiosFHClose", h_fios_fh_close},
    {"libSceFios2", 0x5FEEEB21F63DECFBull, "sceFiosOpGetError", h_fios_op_get_error},
    {"libSceFios2", 0xF8546F2A49D48F52ull, "sceFiosOpGetActualCount", h_fios_op_get_actual_count},
    {"libSceFios2", 0x4A7A104169C62BD2ull, "sceFiosOpWait", h_fios_op_wait},
    {"libSceFios2", 0x6DF828D8EB66AB3Dull, "sceFiosOpIsDone", h_fios_op_is_done},
    {"libSceFios2", 0xE5CC8472294EFC9Dull, "sceFiosOpDelete", h_fios_op_delete},

    {NULL, 0, NULL, NULL},
};
