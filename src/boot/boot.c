#define _GNU_SOURCE
#include "boot/boot.h"

#include "boot/dispatch.h"
#include "loader/dynlib.h"
#include "loader/self.h"
#include "runtime/modules.h"
#include "runtime/modules/libaudioout.h"
#include "runtime/modules/libpad.h"
#include "runtime/runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <time.h>
#include <signal.h>
#include <ctype.h>
#include <math.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <ucontext.h>
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>
#if defined(__x86_64__)
#include <asm/prctl.h>
#endif
#endif

/* Where the guest image lives in host memory. It cannot live at guest address 0:
 * the image owns guest 0 (its first bytes are code and a .init_array runner sits
 * at guest 0x20), and Linux refuses to map below vm.mmap_min_addr (64 KiB here).
 * So the image is loaded at a bias and the RELA relocations the executable
 * carries are applied with that bias; the guest's own code is PC-relative, so it
 * runs unmodified. A guest address is therefore base + guest. */
#define P2_GUEST_BIAS 0x40000000ull

static p2_image *g_image;

/* Address of the shared import dispatcher the patched stubs jump to. It lives
 * in a page of our own, above the image but within rel32 reach of the stubs. */
static uintptr_t g_dispatcher;
static uint8_t *g_stub_area; /* thunks for imports reached through a GOT slot */
static size_t g_stub_area_size;

/* The HLE call the current thread is inside. Declared here because the profiler below reads
 * it from the signal handler; defined for the whole file. */
static __thread const char *t_active_lib;
static __thread const char *t_active_name;
static __thread uint64_t t_active_args[3];
static __thread uint64_t t_active_caller;
static __thread int t_active;

/* ---- P2_PROFILE: where are the guest's threads actually executing? ----------
 *
 * The guest runs natively, so a thread that is parked in guest code (a spin on a value an import
 * answered wrong, or a loop waiting for a state nobody sets) shows up in the harness's thread dump
 * with no HLE frame and no address that means anything. Sampling RIP with SIGPROF and mapping it
 * back to the guest image's offsets gives the guest code itself, which is the evidence needed to
 * read a stall out of the guest's own instructions. Bounded, off unless P2_PROFILE is set.
 */
#define P2_PROF_SLOTS 1024
static struct {
    volatile uintptr_t off;
    volatile unsigned count;
} g_prof[P2_PROF_SLOTS];
static volatile int g_prof_on;
/* The host tid whose consecutive samples land in the guest's decompressor (0x619000-0x61a000 from
 * the image base). P2_THREAD_TRACE=decomp resolves to this, so the thread that does the loading can
 * be followed without knowing its tid in advance. */
static volatile int g_prof_decomp_tid;

/* Per host thread, the last import call it entered. A blocked thread takes no samples, so this is
 * what identifies the primitive it is blocked in: the last line it wrote before it parked. */
#define P2_CALLS_THREADS 32
static struct {
    volatile int tid;
    const char *volatile lib;
    const char *volatile name;
    volatile uint64_t caller;
} g_calls_t[P2_CALLS_THREADS];
static volatile int g_calls_on;

static void prof_note_call(int tid, const char *lib, const char *name, uint64_t caller)
{
    if (!g_calls_on)
        return;
    for (unsigned i = 0; i < P2_CALLS_THREADS; i++) {
        const int t = g_calls_t[i].tid;
        if (t == tid || t == 0) {
            g_calls_t[i].tid = tid;
            g_calls_t[i].lib = lib;
            g_calls_t[i].name = name;
            g_calls_t[i].caller = caller;
            return;
        }
    }
}

/* Per thread: which guest address that thread was sampled at last, and how many samples in a row
 * have landed within 8 bytes of it. That is the identity of the loop a parked thread sits in. */
#define P2_PROF_THREADS 24
static struct {
    volatile int tid;
    volatile uintptr_t off;
    volatile unsigned count;
    const char *volatile lib;   /* the HLE call this thread is inside, if any */
    const char *volatile name;
    volatile uint64_t active;
} g_prof_t[P2_PROF_THREADS];

static void prof_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    if (!g_prof_on || !g_image)
        return;
    const ucontext_t *c = (const ucontext_t *)uc;
    const uintptr_t rip = (uintptr_t)c->uc_mcontext.gregs[REG_RIP];
    const uintptr_t base = (uintptr_t)g_image->base;
    if (rip < base || rip >= base + (uintptr_t)g_image->span)
        return;
    const uintptr_t off = rip - base;
    {
        const int tid = (int)syscall(SYS_gettid);
        for (unsigned i = 0; i < P2_PROF_THREADS; i++) {
            const int t = g_prof_t[i].tid;
            if (t == tid) {
                const uintptr_t last = g_prof_t[i].off;
                if (off >= last && off - last < 8u) {
                    g_prof_t[i].count++;
                    if (off >= 0x619000u && off < 0x61a000u)
                        g_prof_decomp_tid = tid;
                } else if (g_prof_t[i].count > 1u) {
                    g_prof_t[i].count--;
                } else {
                    g_prof_t[i].off = off;
                    g_prof_t[i].count = 1;
                }
                /* The thread-local "inside this import" label is a __thread read, which is safe
                 * here and is what turns a parked thread into "blocked in libX.foo()". */
                if (t_active) {
                    g_prof_t[i].lib = t_active_lib;
                    g_prof_t[i].name = t_active_name;
                    g_prof_t[i].active = t_active_caller;
                } else {
                    g_prof_t[i].lib = NULL;
                    g_prof_t[i].name = NULL;
                    g_prof_t[i].active = 0;
                }
                break;
            }
            if (t == 0) {
                g_prof_t[i].tid = tid;
                g_prof_t[i].off = off;
                g_prof_t[i].count = 1;
                g_prof_t[i].lib = t_active ? t_active_lib : NULL;
                g_prof_t[i].name = t_active ? t_active_name : NULL;
                g_prof_t[i].active = t_active ? t_active_caller : 0;
                break;
            }
        }
    }
    unsigned h = (unsigned)((off >> 3) & (P2_PROF_SLOTS - 1u));
    for (unsigned n = 0; n < 16u; n++) {
        const unsigned k = (h + n) & (P2_PROF_SLOTS - 1u);
        const uintptr_t cur = g_prof[k].off;
        if (cur == off) {
            g_prof[k].count++;
            return;
        }
        if (cur == 0) {
            g_prof[k].off = off;
            g_prof[k].count = 1;
            return;
        }
    }
}

static void *prof_report(void *arg)
{
    (void)arg;
    for (;;) {
        sleep(5);
        uintptr_t top_off[8] = {0};
        unsigned top_n[8] = {0};
        for (unsigned k = 0; k < P2_PROF_SLOTS; k++) {
            const unsigned c = g_prof[k].count;
            if (!c)
                continue;
            for (unsigned i = 0; i < 8u; i++) {
                if (c > top_n[i]) {
                    for (unsigned j = 7u; j > i; j--) {
                        top_n[j] = top_n[j - 1];
                        top_off[j] = top_off[j - 1];
                    }
                    top_n[i] = c;
                    top_off[i] = g_prof[k].off;
                    break;
                }
            }
        }
        unsigned long total = 0;
        for (unsigned k = 0; k < P2_PROF_SLOTS; k++)
            total += g_prof[k].count;
        fprintf(stderr, "[prof] %lu sample(s); hottest guest addresses:", total);
        for (unsigned i = 0; i < 8u && top_n[i]; i++)
            fprintf(stderr, " 0x%llx x%u", (unsigned long long)(top_off[i] + 0x40000000ull),
                    top_n[i]);
        fprintf(stderr, "\n");
        for (unsigned i = 0; i < P2_PROF_THREADS; i++) {
            if (!g_prof_t[i].tid)
                continue;
            fprintf(stderr, "[prof] tid %d: streak at guest 0x%llx x%u\n", g_prof_t[i].tid,
                    (unsigned long long)(g_prof_t[i].off + 0x40000000ull), g_prof_t[i].count);
        }
        for (unsigned i = 0; i < P2_CALLS_THREADS; i++) {
            if (!g_calls_t[i].tid)
                continue;
            fprintf(stderr,
                    "[prof] tid %d: last import call %s.%s from guest 0x%llx\n", g_calls_t[i].tid,
                    g_calls_t[i].lib ? g_calls_t[i].lib : "?",
                    g_calls_t[i].name ? g_calls_t[i].name : "?",
                    (unsigned long long)g_calls_t[i].caller);
        }
        for (unsigned i = 0; i < P2_PROF_THREADS; i++) {
            if (!g_prof_t[i].tid)
                continue;
            if (g_prof_t[i].name)
                fprintf(stderr,
                        "[prof] tid %d: %u sample(s) at guest 0x%llx, inside %s.%s from guest "
                        "0x%llx\n",
                        g_prof_t[i].tid, g_prof_t[i].count,
                        (unsigned long long)(g_prof_t[i].off + 0x40000000ull), g_prof_t[i].lib,
                        g_prof_t[i].name, (unsigned long long)g_prof_t[i].active);
            else
                fprintf(stderr,
                        "[prof] tid %d: %u sample(s) at guest 0x%llx (guest code, no HLE call)\n",
                        g_prof_t[i].tid, g_prof_t[i].count,
                        (unsigned long long)(g_prof_t[i].off + 0x40000000ull));
        }
    }
    return NULL;
}

static void p2_profile_start(void)
{
    const char *e = getenv("P2_PROFILE");
    if (!e || !e[0] || e[0] == '0')
        return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = prof_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL) != 0) {
        fprintf(stderr, "[prof] sigaction(SIGPROF) failed: %s\n", strerror(errno));
        return;
    }
    g_prof_on = 1;
    g_calls_on = 1;
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_interval.tv_usec = 5000;
    it.it_value.tv_usec = 5000;
    if (setitimer(ITIMER_PROF, &it, NULL) != 0) {
        fprintf(stderr, "[prof] setitimer failed: %s\n", strerror(errno));
        g_prof_on = 0;
        return;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, prof_report, NULL) == 0)
        pthread_detach(th);
    fprintf(stderr, "[prof] sampling guest RIP every 5 ms (SIGPROF/ITIMER_PROF)\n");
}

static int g_import_log_budget = 40;
static int g_imports_seen;
static int g_ip_stats_on;
static unsigned long long g_ip_stats_counts[8192];
static const char *g_ip_stats_names[8192];
static void p2_import_stats_dump(void)
{
    int i, n = 0;
    unsigned long long total = 0;
    for (i = 0; i < 8192; i++) {
        if (g_ip_stats_counts[i]) {
            total += g_ip_stats_counts[i];
            n++;
        }
    }
    fprintf(stderr, "[istats] %d imports called, %llu calls total\n", n, total);
    for (int shown = 0; shown < 80; shown++) {
        int best = -1;
        for (i = 0; i < 8192; i++)
            if (g_ip_stats_counts[i] && (best < 0 || g_ip_stats_counts[i] > g_ip_stats_counts[best]))
                best = i;
        if (best < 0)
            break;
        fprintf(stderr, "[istats] %-34s idx=%4d calls=%llu\n",
                g_ip_stats_names[best] ? g_ip_stats_names[best] : "(nid-only)", best,
                g_ip_stats_counts[best]);
        g_ip_stats_counts[best] = 0;
    }
}
static int g_last_import_index = -1;
/* The export whose handler is running right now, so a fault inside the HLE names
 * the import that was called (g_last_import_index alone can be one call behind
 * when the fault happens deeper in). */
/* Thread-local: the timeout report asks every thread what it is inside, and a
 * shared buffer made every thread report whichever import ran last (2026-12-05).
 * The text is formatted only when a report asks for it (p2_guest_active_import);
 * formatting it inside the dispatcher was one snprintf() per import. */
static __thread char g_active_import[96];
/* Set the moment the harness starts reporting the timeout: guest threads are
 * still running then, so a fault they take while the report is being written is
 * part of ending the run, not part of the guest's own path. */
static volatile sig_atomic_t g_run_ended;

/* Diagnostic write watch (gated): the start-up gate object's page is made
 * read-only, so the first thread that writes it faults here and the report names
 * the instruction and thread. The write is then allowed and the page protected
 * again after the instruction retires (single-step in between). */
static volatile uintptr_t g_watch_page;
/* The whole span of pages the watch protected, not only the first one: an object whose
 * `[addr, addr+len)` crosses a page boundary has two read-only pages, and the fault handler
 * used to recognise only `g_watch_page`. A store into the second page then fell through to
 * the fatal-signal path and took the process down with SIGSEGV at an address this runtime
 * had itself made read-only (measured 2026-12-10 (cw): `[boot] SIGSEGV: address 0x...e5c8`,
 * the second page of a `0x220`-byte object watch, run dead at 30 s). */
static volatile uintptr_t g_watch_lo_page, g_watch_hi_page;
/* When set, write reports are limited to this span of the watched page: a heap page holds
 * neighbouring objects whose stores would otherwise use up the report budget before the
 * object of interest is written. */
static volatile uintptr_t g_watch_obj_lo, g_watch_obj_hi;
static volatile uintptr_t g_code_probe_page;

/* Repeatable fetch probe (P2_CODE_COUNT=<hex guest>): the same page fault as the one-shot
 * probe above, but the page is protected again after the instruction retires, so a function
 * that runs every frame can be measured as many times as needed. Each report carries the
 * registers the guest was about to run with: for a method entry that is rdi = this, and for a
 * branch that is the value in rax/rsi/rdx the code tests next, which is what a stuck state
 * machine has to be read from. */
static volatile uintptr_t g_code_count_page;
static volatile uintptr_t g_code_count_target;
static volatile sig_atomic_t g_code_count_step;
static volatile unsigned g_code_count_hits;
/* Faults on the armed page that landed on another address in it. A page whose trap is in force
 * reports them (the page is not executable at all); a page that reports none and also no hits has
 * lost the trap, which is not the same answer as "the code never ran" (measured 2026-12-10: with
 * `P2_CODE_COUNT=402fb3ce` the count was 0 while `P2_BREAK_GUEST=402fb3ce` hit, so the zero was
 * the instrument, not the guest). */
static volatile unsigned g_code_count_offtarget;
/* Fetches that faulted at the armed page's first byte from an instruction that starts in the
 * page before it. The page is not executable, so such an instruction faults at the boundary
 * while RIP is still outside the page; the handler's "RIP inside the page" test missed it and
 * the run died with exit 139 (measured 2026-12-10: `P2_CODE_COUNT=406d07e0`, fault at
 * 0x406d0000 from RIP 0x406cfffe). They are stepped and re-armed, never counted: the target
 * address is not one of them. */
static volatile unsigned g_code_count_crosses;

/* Whether a fault is an instruction that crosses into the armed page. Pure, so the boundary
 * rule is tested without a running guest. */
int p2_code_count_crossing(unsigned long long ip, unsigned long long fault,
                           unsigned long long page);
int p2_code_count_crossing(unsigned long long ip, unsigned long long fault,
                           unsigned long long page)
{
    if (!page)
        return 0;
    if (fault < page || fault >= page + 0x1000ull)
        return 0;
    return ip < page || ip >= page + 0x1000ull;
}
/* Snapshot of the counted page, kept after the cap disarms the trap (`g_code_count_page` is set to 0
 * there), so the summary still names the page it counted. */
static volatile uintptr_t g_code_count_page_armed;
/* 0 counts every hit; P2_CODE_COUNT_MAX sets a cap. The default used to be 8, so every hot
 * function reported exactly "8 hit(s)" whatever its real cadence: the number was the
 * instrument's cap, and it was read as a rate. A capped count answers "did it run", never
 * "how often", so the cap is opt-in now and the run reports in the summary how many hits it
 * actually saw. */
static unsigned g_code_count_max;
static volatile uintptr_t g_code_count_last_rdi;

/* The `this` the count probe last saw, for the module probes: the driver object that owns the
 * per-frame listener vectors is not stored anywhere the app object points at, so the only way
 * to name it is from the call itself. */
uintptr_t p2_code_count_last(void)
{
    return (uintptr_t)g_code_count_last_rdi;
}

/* The repeatable fetch probe's summary line, formatted in one place. Both the report and the
 * late-fault path below need it: a guest thread still executing inside the fetch-protected page
 * while the timeout report runs reaches that path, which used to exit before the count was
 * written, so "the function never ran" and "the run ended before the count could be written"
 * looked the same (2026-12-09: pages 0x40346000, 0x40347000 and 0x40178000 all reported no
 * summary at all). A zero must always be printed: that is what makes it a measured zero. */
int p2_code_count_format(char *out, size_t cap, unsigned hits, unsigned long long guest,
                         unsigned limit, unsigned long long last_rdi)
{
    if (!out || cap == 0)
        return 0;
    int n = snprintf(out, cap,
                     "[gate] code count summary: %u hit(s) at guest 0x%llx (limit %u, last rdi "
                     "0x%llx)\n",
                     hits, guest, limit, last_rdi);
    if (n < 0)
        return 0;
    return (size_t)n < cap ? n : (int)(cap - 1);
}

/* The trap's own state, printed beside the summary.
 *
 * `code count summary: 0 hit(s)` means two opposite things: the guest never fetched that address, or
 * the page was executable again, so no fetch could fault (this build's probes re-protect pages RWX,
 * and so does every path that patches code). The hit count alone cannot tell them apart, and (bx)
 * read such a zero as "the controller's message entry never runs" for a page where
 * `P2_BREAK_GUEST=402fb300` hits on the first frame. A fetch anywhere else on the armed page proves
 * the protection was in force at that moment, so the fault total on the page is printed with the
 * hits: `elsewhere > 0` makes the zero a measured zero, and `elsewhere == 0` says the zero is silent
 * about why. Signal-safe (no allocation, no locks). Read-only. */
int p2_code_count_page_format(char *out, size_t cap, unsigned long long page,
                              unsigned offtarget);
int p2_code_count_page_format(char *out, size_t cap, unsigned long long page,
                              unsigned offtarget)
{
    if (!out || cap == 0)
        return 0;
    int n = snprintf(out, cap,
                     "[gate] code count page 0x%llx: %u fault(s) elsewhere, so the trap was %s\n",
                     page, offtarget,
                     offtarget ? "in force and the count above is measured"
                               : "not shown in force: check P2_BREAK_GUEST before reading a zero as "
                                 "\"never ran\"");
    if (n < 0)
        return 0;
    return (size_t)n < cap ? n : (int)(cap - 1);
}

static volatile sig_atomic_t g_watch_step;
static volatile unsigned g_watch_reports;

/* Range write watch (gated by the GPU watch path): a guest allocation's pages are made read-only
 * so every store into them faults once per page, and the report names the store in stream space
 * (guest draw and packet index), by thread, by host rip, by guest rip and by the HLE import that
 * was executing. The page is left writable afterwards: unlike the read-only probe above, the
 * faulting instruction has to be allowed to retire, and a page is reported once.
 *
 * The counters come from the GNM driver as plain globals, so the report never takes a lock (this
 * runs in a signal handler while the guest thread that took the fault is inside an HLE call). */
extern unsigned long p2_gpu_draws(void);
extern unsigned long long p2_gpu_packets(void);
extern uint64_t p2_guest_active_caller(void);
typedef struct {
    uintptr_t lo, hi;      /* page-aligned span made read-only */
    uintptr_t first, last; /* the exact range the caller asked about */
    const char *tag;
    unsigned reports;      /* how many stores were printed */
    unsigned long long stores;               /* every store the watch saw */
    unsigned long long min_off, max_off;     /* of the stores inside the range */
    unsigned long long f_off;                /* offset of the first store */
    unsigned long long f_draw, f_packet;     /* the first store, in stream space */
    unsigned long long f_guest, f_caller;    /* the guest instruction and its caller */
    char f_import[32];                       /* the HLE export that was running, if any */
    int armed;
    /* >= 0: a store whose value lands in this range arms a second watch at `value + chain_off`, so a
     * pointer field can be watched from before the object it points at exists. */
    int chain_off;
    /* 1: the page is protected again after each reported store (bounded), so the whole history of the
     * field is logged. Off by default: a page the engine writes every frame cannot be trapped on every
     * store without starving the guest (measured 2026-12-13 (is): 0.0 flips/s). */
    int repeat;
} p2_write_range;
/* Four spans, not two: the front-end's own two probes (framework-scene-name, mgr-armed) arm at
 * startup, and a GPU probe that arrives later must still get a slot instead of silently failing
 * (measured 2026-12-11 (fl): `P2_HEAD_WATCH=1` armed nothing because both slots were taken). */
#define P2_WRITE_RANGES 4
static p2_write_range g_write_ranges[P2_WRITE_RANGES];
/* The store whose value is read back after it runs: one instruction is single-stepped, then the
 * destination word is read and printed, and the page is protected again so later stores are seen. */
static __thread int g_range_step = -1;
static __thread uintptr_t g_range_step_addr;
/* The page a repeat watch re-protects after a store that is *outside* its span: that store is let
 * through by a one-instruction window (page read/write, TF set) and the page goes read-only again on
 * the trap, so the watched field keeps its traps while the page's other fields still run.
 *
 * This state is per thread. A guest can fault on a watched page from two threads at once (the
 * default `app lifecycle +0x1e0` watch covers a page a host mutex allocation also lands on); with
 * one shared slot the second fault overwrote or cleared the first thread's step, and the first
 * thread's single-step trap fell through as a fatal signal (exit 133, 2026-12-16 (pq): host
 * pthread_mutex_lock on the watched page while the guest locked ResStreamsManager's mutex). */
static __thread int g_range_page_step = -1;
static __thread uintptr_t g_range_page_addr;

/* The single-step state accessors, used by the handler below and by the two-thread regression test
 * (tests/test_watch_step.c). Each thread owns its slot, so a trap can only clear its own step. */
void p2_range_page_step_set(int i, uintptr_t page)
{
    g_range_page_step = i;
    g_range_page_addr = page;
}

int p2_range_page_step_take(int *i, uintptr_t *page)
{
    if (g_range_page_step < 0)
        return 0;
    if (i)
        *i = g_range_page_step;
    if (page)
        *page = g_range_page_addr;
    g_range_page_step = -1;
    g_range_page_addr = 0;
    return 1;
}
unsigned p2_watch_write_range(uintptr_t addr, uint64_t len, const char *tag);
void p2_watch_write_range_stop(void);

/* What the range write watch has seen: store count and offset range, and the first store with the
 * guest draw, packet, thread-level instruction and HLE export it happened in. Read from the watch
 * checkpoint, so the whole bracket is in one report instead of only the first few lines. */
int p2_watch_write_stats(unsigned i, unsigned long long *stores, unsigned long long *min_off,
                         unsigned long long *max_off, unsigned long long *first_off,
                         unsigned long long *draw, unsigned long long *packet,
                         unsigned long long *guest, unsigned long long *caller, char *imp,
                         size_t cap)
{
    if (i >= P2_WRITE_RANGES || !g_write_ranges[i].armed)
        return 0;
    const p2_write_range *r = &g_write_ranges[i];
    if (stores) *stores = r->stores;
    if (min_off) *min_off = r->min_off;
    if (max_off) *max_off = r->max_off;
    if (first_off) *first_off = r->f_off;
    if (draw) *draw = r->f_draw;
    if (packet) *packet = r->f_packet;
    if (guest) *guest = r->f_guest;
    if (caller) *caller = r->f_caller;
    if (imp && cap) {
        size_t n = strlen(r->f_import);
        if (n >= cap)
            n = cap - 1;
        memcpy(imp, r->f_import, n);
        imp[n] = 0;
    }
    return 1;
}
static unsigned g_bad_args_reports;
static unsigned g_lookalike_reports;

/* Exports that dereference their arguments, and which arguments those are: bit 0
 * is a1, bit 1 is a2. Only these are checked; a handler that takes a scalar must
 * keep seeing the scalar the guest passed. */
static const struct {
    const char *name;
    unsigned pointer_args;
    int size_arg; /* 3 when a3 is a byte/element count, 0 when the function has none */
} kMemoryExports[] = {
    {"memcpy", 3, 3},  {"memmove", 3, 3}, {"memset", 1, 3},  {"memcmp", 3, 3},
    {"memchr", 1, 3},  {"strlen", 1, 0},  {"strnlen", 1, 3}, {"strcpy", 3, 0},
    {"strncpy", 3, 3}, {"strcmp", 3, 0},  {"strncmp", 3, 3}, {"strchr", 1, 0},
    {"strrchr", 1, 0}, {"strstr", 3, 0},  {"strdup", 1, 0},  {"wcslen", 1, 0},
    {"wcscmp", 3, 0},  {"wmemcpy", 3, 3}, {"_Mbtowcx", 2, 3},
};

/* Which entry of kMemoryExports a name matches, or -1. Resolved once per import
 * index and cached: this used to be a strcmp() walk on every call. */
static int memory_rule_for(const char *name)
{
    for (size_t i = 0; i < sizeof(kMemoryExports) / sizeof(kMemoryExports[0]); i++)
        if (strcmp(kMemoryExports[i].name, name) == 0)
            return (int)i;
    return -1;
}

static int memory_args_look_like_pointers(int rule, uint64_t a1, uint64_t a2, uint64_t len)
{
    if (rule < 0)
        return 1;
    if (kMemoryExports[rule].size_arg == 3 && len == 0)
        return 1; /* moving or comparing nothing never dereferences */
    unsigned mask = kMemoryExports[rule].pointer_args;
    if ((mask & 1u) && !p2_hle_guest_pointer(a1, 1))
        return 0;
    if ((mask & 2u) && !p2_hle_guest_pointer(a2, 1))
        return 0;
    return 1;
}

/* One import's static metadata, resolved once per index.
 *
 * Every field here is a property of the image, not of the call: a stub index
 * names one RELA entry, one symbol record, one NID and one library for the whole
 * run. It used to be resolved per call — a walk of the image's string table with
 * two snprintf()s, then a linear scan of the 223-export HLE tables with a strcmp()
 * each, then another strcmp() walk of kMemoryExports — on every one of the 9.2
 * million imports a boot serves (docs/BOOTLOG.md (dg)). The trace's base64 NID
 * text stays out of the cache: only the import trace prints it, and the trace
 * regenerates it there. */
typedef struct {
    char lib[20]; /* the same bound the unimplemented-import report uses */
    const p2_hle_export *exp;
    const p2_hle_fp_export *fexp;
    uint64_t nid;
    int mem_rule;
    int filled;
} p2_import_meta;

#define P2_META_SLOTS 4096
static p2_import_meta g_meta_stub[P2_META_SLOTS];
static p2_import_meta g_meta_got[P2_META_SLOTS];

static const p2_import_meta *import_meta(unsigned index)
{
    unsigned tag = index & 0x7fffffffu;
    if (tag >= P2_META_SLOTS)
        return NULL;
    p2_import_meta *m = (index & 0x80000000u) ? &g_meta_got[tag] : &g_meta_stub[tag];
    if (__atomic_load_n(&m->filled, __ATOMIC_ACQUIRE))
        return m;
    /* Two threads can fill one entry with the same bytes; `filled` is what orders
     * the writes against the reads, so a half-written entry is never used. */
    char lib[20] = "?";
    uint64_t nid = 0;
    if (g_image && g_image->has_dynlib) {
        if (index & 0x80000000u)
            p2_dynlib_describe_symbol(&g_image->dynlib, tag, lib, sizeof(lib), &nid, NULL, 0);
        else
            p2_dynlib_describe_import(&g_image->dynlib, index, lib, sizeof(lib), &nid, NULL, 0);
    }
    snprintf(m->lib, sizeof(m->lib), "%s", lib);
    m->exp = p2_hle_lookup(m->lib, nid);
    m->fexp = m->exp ? NULL : p2_hle_lookup_fp(m->lib, nid);
    m->mem_rule = m->exp ? memory_rule_for(m->exp->name) : -1;
    m->nid = nid;
    __atomic_store_n(&m->filled, 1, __ATOMIC_RELEASE);
    return m;
}

/* The base64 NID text is printed by the import trace only, so it is regenerated
 * there instead of being carried in the cache above. */
static void describe_nid_text(unsigned index, char *out, size_t len)
{
    uint64_t nid = 0;
    char lib[20];
    snprintf(out, len, "?");
    if (!g_image || !g_image->has_dynlib)
        return;
    if (index & 0x80000000u)
        p2_dynlib_describe_symbol(&g_image->dynlib, index & 0x7fffffffu, lib, sizeof(lib), &nid, out,
                                  len);
    else
        p2_dynlib_describe_import(&g_image->dynlib, index, lib, sizeof(lib), &nid, out, len);
}

/* The switches the import path reads are read once: getenv() walks the whole
 * environment on every call, and this path takes millions of them. */
static int gate_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_TRIE_DBG");
        v = e && *e && *e != '0';
    }
    return v;
}

/* P2_TRACE_STUB=<index>: print every call to one stub with the arguments it was
 * handed, the value it returned, and the first eight 16-bit units of its first
 * argument. A string that reaches the guest too short is a count one import
 * earlier, so the way to find it is to read that import's result rather than
 * infer it from what the guest does next (2026-12-06: wcslen's count decides the
 * range the regex engine compiles). */
static int trace_stub_is(unsigned index)
{
    static int want = -2;
    if (want == -2) {
        const char *e = getenv("P2_TRACE_STUB");
        want = (e && *e) ? atoi(e) : -1;
    }
    return want >= 0 && (unsigned)want == index;
}
/* P2_TRACE_IMPORT=<substring>: print every call to an export whose name contains
 * the substring, with the guest address the stub returns to. Whether a guest site
 * that should call an import is reached at all is a measurement: a stub runs only
 * when the code that calls it does, and the return address names that caller
 * (2026-12-08: is the pad-open guard ever reached?). */
static int trace_import_matches(const char *name, unsigned *seen)
{
    static const char *want = (const char *)-1;
    if (want == (const char *)-1) {
        const char *e = getenv("P2_TRACE_IMPORT");
        want = (e && *e) ? e : NULL;
    }
    if (!want || !name || !strstr(name, want))
        return 0;
    return ++*seen <= 24u;
}
/* P2_GPU_TRACE=1: print every libSceGnmDriver and libSceVideoOut call with the
 * milliseconds it took and the value it returned. A guest renderer that stops before
 * it draws is either waiting on one of these or reading a failure code from one, and
 * the order plus the return values is what tells the two apart without guessing. */
static int gpu_trace_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_GPU_TRACE");
        v = e && *e && *e != '0';
    }
    return v;
}

static double trace_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int gpu_trace_lib(const char *lib)
{
    return lib && (!strcmp(lib, "libSceGnmDriver") || !strcmp(lib, "libSceVideoOut") ||
                   !strcmp(lib, "libSceGnm"));
}

static int watch_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_WATCH");
        v = e && *e && *e != '0';
    }
    return v;
}
/* The import stub table's guest address range, recorded while patching it. */
static uint64_t g_stub_lo, g_stub_hi;
static uint64_t g_last_import_caller;
/* Per thread: two guest threads serve imports at once, and a shared value let one
 * thread's import erase the other's caller (a (dk) trip reported guest 0x0). */
static __thread uint64_t g_active_caller;
/* The last import, as its stable parts: the label is formatted only by a report,
 * because formatting it on every call was a snprintf() per import. */
static const char *g_last_lib = "?";
static const char *g_last_exp_name = "?";
static char g_last_lib_uncached[20];
static uint64_t g_last_nid;

static int g_syscalls_seen;
static int g_syscall_log_budget = 48;
static int g_timeout_seconds = 5;

/* Where exit()/abort() leaves the guest stack. */
static sigjmp_buf g_guest_jump;
static int g_guest_exit_jump_ready;
static uint64_t g_last_import_returned;

static void report_hle_stats(void);
static void report_hot_imports(unsigned total);
static void report_hot_sites(void);

/* The import dispatcher, defined below; the fault report prints its address so a
 * crash inside the HLE can be located against the symbol table. */
/* Ring of the most recent imports (library, nid, guest call site), gated by
 * P2_IMPORT_RING. The fault report prints the tail, which names exactly what the guest
 * asked for immediately before it died -- the question a crash address cannot answer. */
#define P2_IMPORT_RING 16384
typedef struct {
    char lib[20];
    unsigned long long nid;
    unsigned long long caller;
    long tid;
} p2_ring_entry;
static long g_main_tid;
static p2_ring_entry g_ring[P2_IMPORT_RING];
static unsigned g_ring_count;
static int g_ring_on = -1;

static int import_ring_on(void)
{
    if (g_ring_on < 0) {
        const char *v = getenv("P2_IMPORT_RING");
        g_ring_on = (v && *v && *v != '0') ? 1 : 0;
    }
    return g_ring_on;
}

p2_dispatch_result p2_import_call(uint32_t index, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5, uint64_t a6, uint64_t guest_rsp,
                                  uint64_t guest_return);
const char *p2_guest_active_import(void)
{
    if (t_active)
        snprintf(g_active_import, sizeof(g_active_import),
                 "%s.%s(0x%llx, 0x%llx, 0x%llx) from guest 0x%llx", t_active_lib, t_active_name,
                 (unsigned long long)t_active_args[0], (unsigned long long)t_active_args[1],
                 (unsigned long long)t_active_args[2], (unsigned long long)t_active_caller);
    return g_active_import;
}

uint64_t p2_guest_active_caller(void)
{
    return g_active_caller;
}

uint64_t p2_guest_last_rbp(void);

/* The guest runs with FS pointing at its own TCB, which means glibc's TLS is no
 * longer reachable from it. Every time control comes back to this harness (a
 * signal handler, the exit callback, the import dispatcher) FS is switched back
 * to the host's before any libc call, and switched to the guest's again before
 * returning to it. */
/* Per thread, not global: glibc's TLS block (and with it the tcache and the arena
 * pointer) belongs to whichever host thread is running. A single global captured
 * on the main thread meant every worker's import put *main's* TLS base back, so
 * malloc/free on AK::IOThread, BankManager, BinkAsy and CheckCallbackThread all
 * shared one thread's tcache — `free(): unaligned chunk detected in tcache 2` and
 * `double free detected in tcache 2`, one run in three (2026-12-05). */
/* One entry per host thread, keyed by the kernel thread id rather than by a
 * __thread variable: a __thread read itself needs FS to point at glibc's TLS, and
 * the whole point here is to recover that base while FS holds the guest's TCB. */
#define P2_HOST_FS_SLOTS 64

typedef struct {
    volatile int32_t tid;
    volatile uint64_t fs;
} host_fs_slot;

static host_fs_slot g_host_fs_slots[P2_HOST_FS_SLOTS];

/* The main thread's TCB is the page at img->tcb and the thread pool's slots follow
 * it at a fixed stride, so every TCB the runtime hands out has a small integer
 * index. That is what makes the host TLS base of an import reachable without asking
 * the kernel whose thread it is: the base is stored at the index of the guest TCB
 * the thread switched to, and one load finds it. */
#define P2_TCB_POOL_COUNT 32
#define P2_TCB_PAGE 0x4000u
/* Reserved, writable memory directly below every TCB. glibc keeps its static TLS
 * block at negative offsets from the FS base, so while FS holds a guest TCB any
 * host TLS access (errno, tcache, locale) writes at TCB - offset instead of the
 * host's own TLS. With the TCB sitting on top of the guest stack, those writes
 * landed in the guest's own frames: measured 2026-12-06 (dk+1) at guest stack
 * 0x207ffc18, which is the canary slot of the frame at rbp 0x207ffc40, and the
 * guest's stack protector then tripped at guest 0x3a287a. The block is 64 KiB
 * because every `__thread` variable the runtime gains moves the offsets further
 * down; nothing legitimate reads this page (the guest has no `%fs:` reference in
 * the whole image) and the guest's stack grows away from it. */
#define P2_TCB_PAD 0x10000u
#define P2_TCB_STRIDE (P2_TCB_PAD + P2_TCB_PAGE)
#define P2_FS_PAIRS (P2_TCB_POOL_COUNT + 1) /* the main TCB plus one per pool slot */

/* A function that returns with the guest's FS in place cannot carry the host's
 * canary check: by then `%fs:0x28` is the guest TCB's own guard (this file copies the
 * guest's guard there), so the epilogue would compare the host's canary with the
 * guest's and abort every call. GCC places the check after the `wrfsbase` in the tail
 * (measured in (dg): `*** stack smashing detected ***` on the first import), so the
 * attribute goes on the functions whose last act is that switch and nowhere else. */
#if defined(__GNUC__) && (__GNUC__ >= 11)
#define P2_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#else
#define P2_NO_STACK_PROTECTOR
#endif

static uint64_t g_tcb_first;
static uint64_t g_fs_pairs[P2_FS_PAIRS];
/* Imports whose thread had to be looked up in the kernel-tid table: on this counter
 * being 0, the call path made no syscall to find the host TLS base at all. Counted
 * on the miss path only, so it costs the fast path nothing. */
static unsigned long long g_fs_pair_misses;
static volatile int g_fs_shared[P2_FS_PAIRS];

#if defined(__linux__) && defined(__x86_64__)
/* FSGSBASE: `rdfsbase`/`wrfsbase` read and write the FS base in one instruction each,
 * where `arch_prctl` is a syscall each way. An import reads FS once and writes it
 * twice, so this is its whole syscall cost (2026-12-06: four syscalls per import, 3
 * of them these). The instruction is usable only when the kernel enabled FSGSBASE in
 * CR4 — a CPU that reports the bit under a kernel that disabled it raises SIGILL
 * instead of doing something harmless — so the only way to know is to execute it. The
 * probe does that once, from p2_boot_run() while the process is still single-threaded,
 * with a temporary SIGILL handler that longjmps out of the fault; fs_get()/fs_set()
 * keep using arch_prctl until a probe has succeeded, so no other caller is ever at
 * risk of running the instruction on a host that rejects it. */
static int g_fsgsbase; /* 0 = not probed, 1 = usable, -1 = not usable */

static sigjmp_buf g_fsgsbase_jmp;
static volatile sig_atomic_t g_fsgsbase_probing;

static void fsgsbase_sigill(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    (void)si;
    (void)ctx;
    if (g_fsgsbase_probing)
        siglongjmp(g_fsgsbase_jmp, 1);
    /* Nothing else runs the instruction without a successful probe, so a SIGILL that
     * is not the probe's is a real fault in guest code. */
    _exit(128 + SIGILL);
}

static void fsgsbase_probe(void)
{
    if (__atomic_load_n(&g_fsgsbase, __ATOMIC_ACQUIRE) != 0)
        return;
    struct sigaction act, old;
    memset(&act, 0, sizeof(act));
    act.sa_sigaction = fsgsbase_sigill;
    act.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&act.sa_mask);
    if (sigaction(SIGILL, &act, &old) != 0) {
        __atomic_store_n(&g_fsgsbase, -1, __ATOMIC_RELEASE);
        return;
    }
    volatile int usable = 0;
    if (sigsetjmp(g_fsgsbase_jmp, 1) == 0) {
        uint64_t base;
        g_fsgsbase_probing = 1;
        __asm__ __volatile__("rdfsbase %0" : "=r"(base));
        __asm__ __volatile__("wrfsbase %0" : : "r"(base) : "memory"); /* the same base */
        g_fsgsbase_probing = 0;
        usable = 1;
    }
    g_fsgsbase_probing = 0;
    sigaction(SIGILL, &old, NULL);
    __atomic_store_n(&g_fsgsbase, usable ? 1 : -1, __ATOMIC_RELEASE);
}

P2_NO_STACK_PROTECTOR static uint64_t fs_get(void)
{
    if (__atomic_load_n(&g_fsgsbase, __ATOMIC_RELAXED) == 1) {
        uint64_t v;
        __asm__ __volatile__("rdfsbase %0" : "=r"(v));
        return v;
    }
    uint64_t v = 0;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &v);
    return v;
}
P2_NO_STACK_PROTECTOR static void fs_set(uint64_t v)
{
    if (__atomic_load_n(&g_fsgsbase, __ATOMIC_RELAXED) == 1) {
        __asm__ __volatile__("wrfsbase %0" : : "r"(v) : "memory");
        return;
    }
    syscall(SYS_arch_prctl, ARCH_SET_FS, v);
}

static int32_t host_tid(void) { return (int32_t)syscall(SYS_gettid); }

/* glibc's stack-protector failure path, overridden so the victim can be named.
 * A canary in this executable fails only when something wrote across that frame,
 * and the return address is the one thing that says which function it was: the
 * SIGABRT report that follows cannot, because abort() has already replaced the
 * stack. Never taken by the guest - a guest canary failure arrives as a call to
 * the __stack_chk_fail import and is reported by libkernel.c. */
void __stack_chk_fail(void);
void __stack_chk_fail(void)
{
    /* The victim's return address: subtract this run's `p2_import_call at 0x...`
     * (printed at start-up) from the boot binary's 0xb4c0 offset for that symbol
     * to get the load base, then addr2line the difference. */
    uint64_t ra = (uint64_t)(uintptr_t)__builtin_return_address(0);
    fprintf(stderr, "[boot] a runtime frame's canary failed; its caller returns to 0x%llx\n",
            (unsigned long long)ra);
    fflush(NULL);
    abort();
}

/* This thread's glibc TLS base, or 0 when the thread never captured one. */
P2_NO_STACK_PROTECTOR static uint64_t host_fs_base(void)
{
    int32_t tid = host_tid();
    for (unsigned i = 0; i < P2_HOST_FS_SLOTS; i++) {
        if (__atomic_load_n(&g_host_fs_slots[i].tid, __ATOMIC_ACQUIRE) == tid)
            return __atomic_load_n(&g_host_fs_slots[i].fs, __ATOMIC_RELAXED);
    }
    return 0;
}

/* The host TLS base of the thread now running with `guest_fs`. One load in the
 * common case; the kernel-tid table is the fallback for a TCB no thread recorded
 * (a guest TCB outside the pool) and for the one case the index cannot answer: two
 * host threads inside the same TCB, which only happens when the pool is exhausted.
 * No stack protector: it is called with the guest's FS installed and its callers switch
 * back, so a canary read here would straddle that switch (see restore_host_fs). */
P2_NO_STACK_PROTECTOR static uint64_t host_fs_for(uint64_t guest_fs)
{
    if (g_tcb_first && guest_fs >= g_tcb_first) {
        uint64_t off = guest_fs - g_tcb_first;
        uint64_t i = off / P2_TCB_STRIDE;
        if ((off & (P2_TCB_STRIDE - 1)) == 0 && i < P2_FS_PAIRS &&
            !__atomic_load_n(&g_fs_shared[i], __ATOMIC_ACQUIRE)) {
            uint64_t host = __atomic_load_n(&g_fs_pairs[i], __ATOMIC_ACQUIRE);
            if (host)
                return host;
        }
    }
    g_fs_pair_misses++;
    return host_fs_base();
}

/* Runs with the guest's FS still installed, and its last act puts the host's back: a
 * canary check in this function reads `%fs:0x28` from the guest TCB in the prologue and
 * from glibc's TLS in the epilogue, so when the two guards differ it reports a stack
 * smash that never happened and aborts - measured 2026-12-06 (du) as
 * `[boot] a runtime frame's canary failed; its caller returns to ...` inside this
 * function (offset 0xb560..0xb60c in the boot binary), after the first flip, in two of
 * six runs and in the only 45 s run tried. The repository's rule for a function whose
 * last act is an FS switch applies here for the same reason. */
P2_NO_STACK_PROTECTOR static void restore_host_fs(void)
{
    uint64_t base = host_fs_for(fs_get());
    if (base)
        fs_set(base);
}

/* Switch this thread to `guest_fs` (a TCB the runtime handed out) and record the host
 * TLS base it has to come back to. Called while FS still points at glibc's TLS, so the
 * record is one store and every later import finds it by index instead of a gettid. */
P2_NO_STACK_PROTECTOR void p2_guest_fs_enter(uint64_t guest_fs)
{
    uint64_t host = fs_get();
    if (g_tcb_first && guest_fs >= g_tcb_first && host) {
        uint64_t off = guest_fs - g_tcb_first;
        uint64_t i = off / P2_TCB_STRIDE;
        if ((off & (P2_TCB_STRIDE - 1)) == 0 && i < P2_FS_PAIRS) {
            uint64_t expected = 0;
            if (!__atomic_compare_exchange_n(&g_fs_pairs[i], &expected, host, 0, __ATOMIC_RELEASE,
                                             __ATOMIC_RELAXED) &&
                expected != host)
                __atomic_store_n(&g_fs_shared[i], 1, __ATOMIC_RELEASE); /* one TCB, two threads */
        }
    }
    fs_set(guest_fs);
}

/* How many host-FS slots are in use: a guest thread that finds none runs host code
 * on the guest's TLS, which is how a libc call ends up reading 0x308. */
static unsigned host_fs_slots_used(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < P2_HOST_FS_SLOTS; i++)
        if (__atomic_load_n(&g_host_fs_slots[i].tid, __ATOMIC_ACQUIRE) != 0)
            n++;
    return n;
}

/* Called at the start of every host thread that will run guest code, while its FS
 * still points at glibc's own TLS. */
void p2_host_fs_capture(void)
{
    int32_t tid = host_tid();
    uint64_t fs = fs_get();
    for (unsigned i = 0; i < P2_HOST_FS_SLOTS; i++) {
        if (__atomic_load_n(&g_host_fs_slots[i].tid, __ATOMIC_ACQUIRE) == tid) {
            __atomic_store_n(&g_host_fs_slots[i].fs, fs, __ATOMIC_RELEASE);
            return;
        }
    }
    for (unsigned i = 0; i < P2_HOST_FS_SLOTS; i++) {
        int32_t empty = 0;
        if (__atomic_compare_exchange_n(&g_host_fs_slots[i].tid, &empty, tid, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_host_fs_slots[i].fs, fs, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* The FS base the guest thread that is inside an import was running with. An
 * export that must call guest code (libSceNetCtl's callback pump) puts this back
 * before the call and the host's FS back after it. */
static __thread uint64_t t_guest_thread_fs;
/* The guest's rsp at the import site, passed by the trampoline: the words above it
 * are the guest's stack arguments, which an export taking more than six needs. */
static __thread uint64_t t_guest_stack;

/* Reads the guest's n-th stack argument. The trampoline records the guest rsp as
 * it stands after the stub's call returned, i.e. pointing at the first stack
 * argument, so argument n is the n-th word from there. Returns 0 when there is no
 * such readable word. */
int p2_guest_stack_word(unsigned n, uint64_t *out)
{
    if (!out)
        return 0;
    uint64_t rsp = t_guest_stack;
    if (!rsp)
        return 0;
    uint64_t addr = rsp + (uint64_t)n * 8;
    if (!p2_hle_guest_pointer(addr, 8))
        return 0;
    *out = *(const uint64_t *)(uintptr_t)addr;
    return 1;
}

/* Set while this thread runs the GNM submission path. A guest function called from inside a
 * submission on the same thread runs without that thread's guest context and faults inside the
 * import dispatcher (measured 2026-12-11: a call from the present path died with SIGSEGV at a
 * host stack guard page, `rsp 0x207eed60`, with the target's vtable address still in `rax`).
 * Refusing it keeps the port alive and names the call instead of crashing on it. The guard is
 * per thread: a submission on one thread must not refuse a legitimate guest callback (a qsort
 * comparator) running on another thread (measured 2026-12-16 (ph): the global flag refused 8
 * comparator calls per tutorial run while the submission thread held it). */
static __thread volatile int t_guest_call_locked;

void p2_guest_call_lock(int on)
{
    t_guest_call_locked = on ? 1 : 0;
}

uint64_t p2_hle_call_guest4(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    if (!fn)
        return 0;
    if (t_guest_call_locked) {
        static int told;
        if (told++ < 8)
            fprintf(stderr,
                    "[guest-call] refused 0x%llx(0x%llx, 0x%llx): called from the GNM submission "
                    "path, where the guest thread context is not the guest's own\n",
                    (unsigned long long)fn, (unsigned long long)a1, (unsigned long long)a2);
        return 0;
    }
    uint64_t host = fs_get();
    fs_set(t_guest_thread_fs ? t_guest_thread_fs : host);
    uint64_t (*callee)(uint64_t, uint64_t, uint64_t, uint64_t) =
        (uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))(uintptr_t)fn;
    uint64_t result = callee(a1, a2, a3, a4);
    fs_set(host);
    return result;
}

uint64_t p2_hle_call_guest(uint64_t fn, uint64_t a1, uint64_t a2)
{
    return p2_hle_call_guest4(fn, a1, a2, 0, 0);
}

uint64_t p2_guest_fs_get(void) { return fs_get(); }
void p2_guest_fs_set(uint64_t value) { fs_set(value); }
/* The FS base of the host thread that is running right now. A guest thread's
 * body must put this back before it returns: the runtime puts libc's TLS base
 * back around every import, but the return from the guest entry point happens
 * outside any import, so glibc's own thread-exit cleanup would run with FS still
 * pointing at the guest TCB (2026-12-05: `__res_iclose` faulted on `0x10(%rbx)`
 * with rbx = 0 because the resolver state it read came from guest memory). */
uint64_t p2_host_fs_get(void) { return fs_get(); }
#else
/* Not x86-64 Linux: no FSGSBASE and no guest FS to switch, so the import path reports
 * the slow path and p2_boot_run()'s probe line says so. */
static int g_fsgsbase;
static void fsgsbase_probe(void) {}
static uint64_t fs_get(void) { return 0; }
static void fs_set(uint64_t v) { (void)v; }
static uint64_t host_fs_base(void) { return 0; }
static uint64_t host_fs_for(uint64_t guest_fs)
{
    (void)guest_fs;
    return 0;
}
void p2_guest_fs_enter(uint64_t guest_fs) { fs_set(guest_fs); }
void p2_host_fs_capture(void) {}
static int32_t host_tid(void) { return 0; }
#endif

static uint8_t *host_of(const p2_image *img, uint64_t guest) { return img->base + guest; }

const char *p2_guest_label(const p2_image *img, uint64_t host_addr, char *buf, size_t buf_len)
{
    if (!img || !img->base || host_addr < (uint64_t)(uintptr_t)img->base ||
        host_addr >= (uint64_t)(uintptr_t)img->base + img->span) {
        snprintf(buf, buf_len, "outside the image");
        return buf;
    }
    uint64_t addr = host_addr - (uint64_t)(uintptr_t)img->base;
    for (uint16_t i = 0; i < img->elf.ph_count; i++) {
        const p2_segment *seg = &img->elf.segments[i];
        if (seg->type != P2_PT_LOAD)
            continue;
        if (addr >= seg->vaddr && addr < seg->vaddr + seg->mem_size) {
            snprintf(buf, buf_len, "guest 0x%llx (LOAD %u %s)", (unsigned long long)addr, (unsigned)i,
                     seg->flags & P2_PF_X ? "rx" : "rw");
            return buf;
        }
    }
    snprintf(buf, buf_len, "guest 0x%llx", (unsigned long long)addr);
    return buf;
}

static void write_str(const char *s)
{
    size_t n = strlen(s);
    while (n) {
        ssize_t w = write(STDERR_FILENO, s, n);
        if (w <= 0)
            return;
        s += w;
        n -= (size_t)w;
    }
}

/* The gate probe runs inside an import call with the guest's frame below us; stdio
 * there can fault on its own (2026-12-05: a gated run died at 0x308 inside libc while
 * the default run reached guest 0x34b142). Format into a small buffer and write(2) it. */
static void gate_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        write_str(buf);
}

/* The guest's frame pointer chain, printed in guest terms. Only frames inside the
 * guest stack are trusted; a bogus rbp ends the walk instead of faulting in the
 * handler. Used by the fault report and by the timeout report, because "where is
 * it spinning" is the same question as "where did it die". */
static void report_backtrace(uint64_t rbp, uint64_t rsp, char *ipwhere, size_t ipwhere_len)
{
    if (!g_image || !g_image->stack)
        return;
    uint64_t lo = (uint64_t)(uintptr_t)g_image->stack;
    uint64_t hi = lo + g_image->stack_size;
    uint64_t frame = rbp;
    write_str("       backtrace:");
    int shown = 0;
    for (int depth = 0; depth < 16 && frame >= lo && frame + 16 <= hi && (frame & 7) == 0; depth++) {
        uint64_t next, ret;
        memcpy(&next, (void *)(uintptr_t)frame, 8);
        memcpy(&ret, (void *)(uintptr_t)(frame + 8), 8);
        char l[320];
        p2_guest_label(g_image, ret, ipwhere, ipwhere_len);
        snprintf(l, sizeof(l), "\n         0x%llx (%s)", (unsigned long long)ret, ipwhere);
        write_str(l);
        shown++;
        if (next <= frame)
            break;
        frame = next;
    }
    if (!shown) {
        write_str(" (no frame chain)");
        /* Fallback: scan the faulting stack for return addresses inside the image.
         * A broken rbp chain still leaves the call sites on the stack, and this is
         * what names the subsystem that called into the faulting function. */
        const char *scan = getenv("P2_STACK_SCAN");
        if (scan && *scan && *scan != '0' && g_image) {
            const uint64_t lo = (uint64_t)(uintptr_t)g_image->base;
            const uint64_t hi = lo + g_image->span;
            const uint64_t *sp = (const uint64_t *)(uintptr_t)(rsp & ~7ull);
            char sline[160];
            unsigned shown = 0;
            for (unsigned i = 0; i < 4096 && shown < 16; i++) {
                uint64_t v = 0;
                if ((uint64_t)(uintptr_t)sp & 0x7fffull)
                    break;
                v = sp[i];
                if (v >= lo && v < hi) {
                    snprintf(sline, sizeof(sline), "\n       stack[%u] 0x%llx (guest 0x%llx)", i,
                             (unsigned long long)v, (unsigned long long)(v - 0x40000000ull));
                    write_str(sline);
                    shown++;
                }
            }
        }
    }
    write_str("\n");
}

/* One line per thread, written from that thread's own signal context. Uses only
 * write() and lseek-free syscalls so it is safe inside a handler. */
/* P2_NO_STACK_PROTECTOR: a signal handler is entered with whatever FS the
 * interrupted code had, and it restores the host's base partway through, so a
 * canary read in the prologue would be compared against a different FS base in
 * the epilogue (measured 2026-12-06 (dl): a SIGABRT arriving from guest code made
 * this handler's own canary "fail" and turned every report into exit 134). */
P2_NO_STACK_PROTECTOR static void thread_sample_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    char line[320];
#if defined(__x86_64__)
    unsigned long long ip = (unsigned long long)uc->uc_mcontext.gregs[REG_RIP];
    unsigned long long rsp = (unsigned long long)uc->uc_mcontext.gregs[REG_RSP];
    long tid = (long)syscall(SYS_gettid);
    long in_image = 0;
    if (g_image && ip >= (unsigned long long)(uintptr_t)g_image->base &&
        ip < (unsigned long long)(uintptr_t)g_image->base + g_image->span)
        in_image = (long)(ip - (unsigned long long)(uintptr_t)g_image->base);
    const char *act = p2_guest_active_import();
    int n = snprintf(line, sizeof(line),
                     "\n       thread %ld at 0x%llx (guest %s0x%llx) rsp 0x%llx%s%s",
                     tid, ip, in_image ? "0x" : "", in_image ? (unsigned long long)in_image : ip,
                     rsp, act[0] ? " in " : "", act[0] ? act : "");
#else
    int n = snprintf(line, sizeof(line), "\n       thread sample unavailable on this host");
#endif
    if (n > 0)
        write(2, line, (size_t)n);
}

/* Asks every thread in the process for its current rip. The answer lines are
 * printed before the timeout report that triggered them. */
/* P2_THREAD_TAIL=1: at the report, print the last imports each guest thread made,
 * with the guest call site. A guest that stops presenting while every thread waits
 * has one thread that stopped *before* the wait, and its import history is the only
 * record of what it was doing; the thread dump alone shows where they are stuck, not
 * what led there. */
static void report_import_tails(void)
{
    if (!import_ring_on())
        return;
    long tids[64];
    unsigned ntid = 0;
    unsigned count = g_ring_count < P2_IMPORT_RING ? g_ring_count : P2_IMPORT_RING;
    for (unsigned k = 0; k < count && ntid < 64; k++) {
        const p2_ring_entry *e = &g_ring[(g_ring_count - count + k) % P2_IMPORT_RING];
        int seen = 0;
        for (unsigned t = 0; t < ntid; t++)
            if (tids[t] == e->tid)
                seen = 1;
        if (!seen)
            tids[ntid++] = e->tid;
    }
    for (unsigned t = 0; t < ntid; t++) {
        fprintf(stderr, "       last imports of thread %ld:\n", tids[t]);
        unsigned shown = 0;
        for (unsigned k = count; k-- > 0 && shown < 8;) {
            const p2_ring_entry *e = &g_ring[(g_ring_count - count + k) % P2_IMPORT_RING];
            if (e->tid != tids[t])
                continue;
            const p2_hle_export *x = p2_hle_lookup(e->lib, e->nid);
            fprintf(stderr, "         %s.%s (nid 0x%llx) from guest 0x%llx\n", e->lib,
                    x ? x->name : "(unimplemented)", e->nid, e->caller);
            shown++;
        }
    }
}

static void sample_all_threads(void)
{
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    char buf[4096];
    long n;
    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        for (long off = 0; off < n;) {
            struct {
                unsigned long long ino;
                long long off;
                unsigned short reclen;
                unsigned char type;
                char name[];
            } *d = (void *)(buf + off);
            if (d->reclen == 0) {
                off = n;
                break;
            }
            off += d->reclen;
            long tid = 0;
            for (const char *p = d->name; *p >= '0' && *p <= '9'; p++)
                tid = tid * 10 + (*p - '0');
            if (tid > 0)
                syscall(SYS_tgkill, getpid(), tid, SIGURG);
        }
    }
    close(fd);
    struct timespec pause = {0, 250 * 1000 * 1000};
    nanosleep(&pause, NULL);
}

/* Faults: the interesting question is always "where in the game's code". RIP,
 * the faulting data address and the frame chain are printed in guest terms so
 * the report can be matched against the disassembly directly. */
/* Gated write detector: make the page holding `addr` read-only so the next store into it
 * faults, and the handler logs the effective address, the writing thread and the guest
 * rip before letting the store through. Used to answer "who writes this member, if
 * anyone" for a block the guest allocates (docs/BOOTLOG.md, 2026-12-05 (af)). */
void p2_watch_write_page(uintptr_t addr)
{
    if (g_watch_page)
        return;
    uintptr_t page = addr & ~(uintptr_t)0xfff;
    if (!p2_hle_guest_pointer(addr, 8) && !addr)
        return;
    if (mprotect((void *)page, 4096, PROT_READ) == 0) {
        g_watch_page = page;
        g_watch_lo_page = page;
        g_watch_hi_page = page + 4096u;
        char line[160];
        snprintf(line, sizeof(line), "[gate] watching page 0x%llx for writes (block 0x%llx)\n",
                 (unsigned long long)page, (unsigned long long)addr);
        write_str(line);
    }
}


/* The value a single store instruction is about to write, decoded from its own bytes and the faulting
 * register file. No single step is used: the store has not run, and the source register already holds
 * the value. Returns 1 when the encoding is one of the forms below, 0 otherwise (the caller then
 * prints the value as unknown instead of guessing).
 *
 *   REX.W 89 /r      mov  r64 -> r/m64          (value = reg field)
 *        89 /r        mov  r32 -> r/m32
 *   REX.W C7 /0 imm  mov  r/m64, imm32          (value = sign-extended imm32)
 *        C7 /0 imm    mov  r/m32, imm32
 */
static int store_value_at(uint64_t ip, const greg_t *g, uint64_t *out)
{
    static const int order[16] = {REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI,
                                  REG_RBP, REG_RSP, REG_R8,  REG_R9,  REG_R10, REG_R11,
                                  REG_R12, REG_R13, REG_R14, REG_R15};
    unsigned char b[12];
    for (int i = 0; i < 8; i++) {
        if (!p2_hle_guest_pointer((uintptr_t)ip + (uintptr_t)i, 1))
            return 0;
        b[i] = *(const unsigned char *)(uintptr_t)(ip + (uintptr_t)i);
    }
    int i = 0;
    int rex = -1, op = -1;
    /* Any legacy prefix byte is skipped; the store encodings below carry none, but a redundant 0x66 is
     * harmless and skipping it keeps the decoder from refusing an instruction it could read. */
    while (i < 3 && (b[i] == 0x66 || b[i] == 0x67 || b[i] == 0xf3 || b[i] == 0xf2))
        i++;
    if (b[i] >= 0x40 && b[i] <= 0x4f) {
        rex = b[i];
        i++;
    }
    op = b[i++];
    if (op != 0x89 && op != 0xc7)
        return 0;
    unsigned char m = b[i];
    if ((m >> 6) == 3) /* register-to-register: not a store into memory */
        return 0;
    int imm_form = 0;
    const int reg = p2_store_src_index(b, &imm_form);
    if (reg < 0 && !imm_form)
        return 0;
    if (imm_form) {
        int off = i + 1;
        const int mod = m >> 6;
        if (mod == 1)
            off += 1;
        else if (mod == 2)
            off += 4;
        if ((m & 7) == 4) /* SIB present */
            off += 1;
        int imm = 0;
        if (!p2_hle_guest_pointer((uintptr_t)(ip + (uint64_t)off), 4))
            return 0;
        memcpy(&imm, (const void *)(uintptr_t)(ip + (uint64_t)off), 4);
        if (rex > 0 && (rex & 0x8))
            *out = (uint64_t)(int64_t)imm;
        else
            *out = (uint64_t)(uint32_t)imm;
        return 1;
    }
    if (reg < 0 || reg > 15)
        return 0;
    if (rex > 0 && (rex & 0x8))
        *out = (uint64_t)g[order[reg]];
    else
        *out = (uint64_t)(uint32_t)g[order[reg]];
    return 1;
}

/* Object-precise write watch: protects the page holding [addr, addr+len) and reports only the
 * stores that land inside that span, so a heap page shared with hot neighbours still names the
 * writer of this object's fields. Used to find who writes a chosen front-end field. */
void p2_watch_write_obj(uintptr_t addr, uint64_t len)
{
    if (!addr || !len || g_watch_page)
        return;
    if (!p2_hle_guest_pointer(addr, (size_t)len))
        return;
    uintptr_t lo = addr & ~(uintptr_t)0xfff;
    uintptr_t hi = (uintptr_t)(addr + len + 0xfffull) & ~(uintptr_t)0xfff;
    if (mprotect((void *)lo, (size_t)(hi - lo), PROT_READ) != 0)
        return;
    g_watch_obj_lo = addr;
    g_watch_obj_hi = addr + len;
    g_watch_page = lo;
    g_watch_lo_page = lo;
    g_watch_hi_page = hi;
    char line[160];
    snprintf(line, sizeof(line), "[gate] watching object 0x%llx..0x%llx for writes (%llx byte(s) of pages)\n",
             (unsigned long long)addr, (unsigned long long)(addr + len),
             (unsigned long long)(hi - lo));
    write_str(line);
}

/* Arms the range write watch over [addr, addr+len): every page of the span is made read-only and
 * the first store into each page is reported by the fault handler. Returns 1 when at least one
 * page was protected, 0 when the kernel refused (the caller then has no write log). Used by the
 * GPU watch path to answer "who wrote these bytes" for a guest allocation. */
static unsigned watch_range_impl(uintptr_t addr, uint64_t len, const char *tag, int chain_off,
                                 int repeat)
{
    if (!addr || !len)
        return 0;
    for (int i = 0; i < P2_WRITE_RANGES; i++) {
        if (g_write_ranges[i].armed)
            continue;
        uintptr_t lo = addr & ~(uintptr_t)0xfff;
        uintptr_t hi = (uintptr_t)(addr + len + 0xfffull) & ~(uintptr_t)0xfff;
        if (hi <= lo)
            return 0;
        if (mprotect((void *)lo, (size_t)(hi - lo), PROT_READ) != 0)
            return 0;
        g_write_ranges[i].lo = lo;
        g_write_ranges[i].hi = hi;
        g_write_ranges[i].first = addr;
        g_write_ranges[i].last = addr + len;
        g_write_ranges[i].tag = tag;
        g_write_ranges[i].chain_off = chain_off;
        g_write_ranges[i].repeat = repeat;
        g_write_ranges[i].reports = 0;
        g_write_ranges[i].armed = 1;
        char line[224];
        snprintf(line, sizeof(line),
                 "[writewatch] armed on 0x%llx..0x%llx (%llu byte(s), %llu page(s)): %s\n",
                 (unsigned long long)addr, (unsigned long long)(addr + len),
                 (unsigned long long)len, (unsigned long long)((hi - lo) / 4096u),
                 tag ? tag : "range");
        write_str(line);
        return 1;
    }
    return 0;
}

/* Arms a range and chains it: the value stored into [addr, addr+len) is read back after the store
 * (a one-instruction single step) and a second watch is armed at `value + chain_off`. That is how a
 * pointer field is followed from before the object it points at exists: watch the pointer word, then
 * the object's own field. */
unsigned p2_watch_write_range_chain(uintptr_t addr, uint64_t len, const char *tag, int chain_off)
{
    return watch_range_impl(addr, len, tag, chain_off, 0);
}

unsigned p2_watch_write_range(uintptr_t addr, uint64_t len, const char *tag)
{
    return watch_range_impl(addr, len, tag, -1, 0);
}

/* Same watch, but every store into the span is reported: the page is protected again after each one,
 * up to 64 reports. Opt-in only, because a live page cannot be trapped on every store for free. */
unsigned p2_watch_write_repeat(uintptr_t addr, uint64_t len, const char *tag)
{
    return watch_range_impl(addr, len, tag, -1, 1);
}

/* Puts every watched span back to read/write, so a late store cannot fault while the harness is
 * ending the run. */
void p2_watch_write_range_stop(void)
{
    for (int i = 0; i < P2_WRITE_RANGES; i++) {
        if (!g_write_ranges[i].armed)
            continue;
        mprotect((void *)g_write_ranges[i].lo, (size_t)(g_write_ranges[i].hi - g_write_ranges[i].lo),
                 PROT_READ | PROT_WRITE);
        g_write_ranges[i].armed = 0;
    }
}

/* ---- gated INT3 sample of the resource registry sites ---------------------- *
 * The two virtual lookups that return the record registration consumes, and the
 * insert that reports "Resource already defined.", are guest code in the middle of
 * loops that run 14 000 times. Sampling them without perturbing the run means a
 * one-byte INT3 at the site, the original byte restored before the instruction
 * runs, a single step, and the trap put back: the guest's stack and registers are
 * exactly what they would have been, because the only thing that changed is one
 * code byte for the length of one instruction.
 *
 * Two sites per call: the instruction *before* (the call itself, where the
 * registers and the key bytes are the ones the guest passes) and the instruction
 * *after* (where the return value is). Each pair prints the first record it sees
 * and every record whose result is null, which is exactly the failing records.
 */
typedef struct {
    uint64_t before; /* guest offsets of the call and of the instruction after it */
    uint64_t after;
    const char *what;
} p2_int3_pair;

static const p2_int3_pair kInt3Pairs[] = {
    {0x474efe, 0x474f00, "lookup A ([obj+0x18])"},
    {0x474f6a, 0x474f70, "lookup B ([obj+0x20])"},
    /* insert: file 0x478120 (call) and 0x47812b (after `mov bl,[rbp-0x2c0]`).
     * guest = file - 0x67f0, and getting that subtraction wrong by one page put
     * the trap inside another function's instruction, which is what killed the
     * earlier armed runs. */
    {0x471930, 0x47193b, "insert"},
    /* The compare that decides "same key": the insert callee 0x8936d0 (reached by the
     * `call` at 0x471930, rel32 +0x421d9b) calls memcmp at 0x914c40 from guest
     * 0x893763 with %rdi = stored key bytes, %rsi = presented key bytes,
     * %rdx = min(len), %rbx = stored length, %r13 = presented length,
     * %r12 = the presented std::string object. A single site, reported at once. */
    {0x893763, 0x893763, "compare-flag (memcmp @0x914c40, edx!=0 path)"},
    /* The path this build takes: the third argument is 0, so 0x8936d0 jumps to
     * 0x893790 and compares at 0x8937c6 with %rsi = stored key bytes
     * ([r14+0x28], heap when [r14+0x40]>=0x10), %rdi = presented key bytes
     * ([r12+8], heap when [r12+0x20]>=0x10), %rbx = stored length ([r14+0x38]),
     * %r13 = presented length ([r12+0x18]), %rdx = min of the two. */
    {0x8937c6, 0x8937c6, "compare (memcmp @0x914c40, edx==0 path)"},
};
#define P2_INT3_PAIRS (sizeof(kInt3Pairs) / sizeof(kInt3Pairs[0]))
#define P2_INT3_SITES (P2_INT3_PAIRS * 2)

typedef struct {
    uint64_t host;
    uint8_t orig;
    unsigned hits;
} p2_int3_site;

static p2_int3_site g_int3[P2_INT3_SITES];
static unsigned g_int3_count;
static uint64_t g_int3_pending[P2_INT3_PAIRS][12];
static unsigned g_int3_printed[P2_INT3_PAIRS];

/* Gated: P2_INT3=0 disables, P2_INT3_SKIP=<n> starts after n hits per site. */
static void int3_report(unsigned pair, unsigned slot, const ucontext_t *uc);

static void int3_install_one(uint64_t guest, unsigned slot)
{
    if (!g_image)
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)guest;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return;
    if (!g_int3[slot].host) {
        /* First arm of this slot: remember the original byte once, so a re-arm
         * after a sample restores the same value. */
        g_int3[slot].host = host;
        g_int3[slot].orig = *(volatile uint8_t *)host;
        g_int3[slot].hits = 0;
    }
    if (*(volatile uint8_t *)host != 0xcc)
        *(volatile uint8_t *)host = 0xcc;
    /* What the site really is, so a wrong boundary shows up here instead of as a
     * guest crash: the byte we replaced and the five bytes that follow it. Logged
     * once per slot. */
    if (g_int3[slot].hits)
        return;
    g_int3[slot].hits = 1;
    char line[320];
    const unsigned char *b = (const unsigned char *)(uintptr_t)host;
    snprintf(line, sizeof(line),
             "[gate] INT3 site %u guest 0x%llx: %02x %02x %02x %02x %02x %02x (original 0x%02x)\n",
             slot, (unsigned long long)guest, 0xcc, b[1] & 0xff, b[2], b[3], b[4], b[5],
             g_int3[slot].orig);
    write_str(line);
}

/* ---- gated filter at the record gate (guest 0x471601) --------------------- *
 * The registry's key preparer reads one record member into the key's %d and skips
 * the first insert when that member is zero. The bytes are the whole story:
 *
 *   guest 0x4715f7  48 8b 85 10 fd ff ff   mov rax,[rbp-0x2f0]   ; the record
 *   guest 0x4715fe  8b 48 14               mov ecx,[rax+0x14]     ; the key's %d
 *   guest 0x471601  85 c9                  test ecx,ecx           ; <- the filter
 *   guest 0x471603  0f 84 24 01 00 00      je 0x47172d            ; zero: skip this key
 *   guest 0x471609  4c 8d bd 98 fe ff ff   lea r15,[rbp-0x168]    ; name string object
 *   guest 0x471636  e8 35 fe ef ff         call 0x371470          ; "%s|%d" into the key
 *
 * 85 c9 is a whole instruction, so a one-byte INT3 at 0x471601 replaces no operand
 * byte. On the trap the original byte goes back, the guest resumes at the site with
 * TF set, the guest's own `test` runs, and the TF trap that follows (at 0x471603, still
 * before the branch and before anything the branch does) re-arms the byte. That is
 * one extra signal per record and no change to any register, flag, stack byte or
 * visible memory: ecx is captured from the guest's own load, not written by us.
 *
 * The filter reports only records whose member is zero -- the ones that take the
 * skip edge -- and dumps the record, the name string object at [rbp-0x168] and the
 * guest frame chain, because that is what names the code leaving the names null.
 * Gated: P2_INT3_NULLKEY=1 on its own, or P2_INT3=1 (P2_INT3_ONLY=n leaves it off).
 */
typedef struct {
    uint64_t guest;      /* the site, in guest terms */
    unsigned len;        /* length of the instruction the trap replaces */
    const char *what;    /* what the filter selects */
    int (*match)(const ucontext_t *uc); /* evaluated at the trap, before the instruction */
    int partner;         /* site armed when this one fires (-1: none), so the two never
                          * re-arm the instruction about to run */
    uintptr_t host;
    uint8_t orig;
    int live;            /* 0xcc is in place */
    unsigned hits;
    unsigned reports;
} p2_nk_site;

static int nk_kind_zero(const ucontext_t *uc) /* site 0: a zero member and a NULL name */
{
    if ((uint32_t)uc->uc_mcontext.gregs[REG_RCX] != 0)
        return 0;
    uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    if (!rbp || !p2_hle_guest_pointer(rbp - 0x2f0, 8) || !p2_hle_guest_pointer(rbp - 0x168, 24))
        return 0;
    uint64_t rec = *(volatile uint64_t *)(uintptr_t)(rbp - 0x2f0);
    if (!rec || !p2_hle_guest_pointer(rec + 0x14, 8))
        return 0;
    uint64_t data = *(volatile uint64_t *)(uintptr_t)(rbp - 0x168);
    uint64_t cap = *(volatile uint64_t *)(uintptr_t)(rbp - 0x150);
    /* The key's %s is [rbp-0x168] when the object is long, and the object's own address
     * when it is short; only the long form can be NULL, and that is the state a
     * moved-from or never-filled std::string leaves behind. */
    return cap >= 0x10 && data == 0;
}

static int nk_key_null(const ucontext_t *uc) /* site 1: a key naming a null string */
{
    /* The key is written into a std::string local, and which slot that is differs by
     * entry into the shared tail (the insert reads rbp-0x290 while one build writes
     * rbp-0x238), so the filter looks for the text itself in the frame window rather
     * than betting on one slot. Only a key whose %s was NULL contains "(null)"; a real
     * resource name cannot. */
    uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    if (!rbp || !p2_hle_guest_pointer(rbp - 0x320, 0x160))
        return 0;
    const unsigned char *w = (const unsigned char *)(uintptr_t)(rbp - 0x320);
    for (int i = 0; i + 6 <= 0x160; i++)
        if (w[i] == '(' && w[i + 1] == 'n' && w[i + 2] == 'u' && w[i + 3] == 'l' &&
            w[i + 4] == 'l' && w[i + 5] == ')')
            return 1;
    return 0;
}

/* The guest's own formatting helper, entered with the key format in %rsi. The return
 * address the call pushed at [rsp] names the caller exactly, which a frame chain could
 * not do: the two null keys are formatted into a heap string, so their call did not
 * come through the stack-buffer build the record gate samples. */
static int nk_key_format(const ucontext_t *uc)
{
    uint64_t base = (uint64_t)(uintptr_t)(g_image ? g_image->base : 0);
    if (!base || (uint64_t)uc->uc_mcontext.gregs[REG_RSI] != base + (uint64_t)0x971601)
        return 0;
    /* Only the builds that hand the format a NULL name: a real resource never does, and
     * those are the two records whose keys become "(null)|0". */
    return (uint64_t)uc->uc_mcontext.gregs[REG_RDX] == 0;
}

/* The key build itself, at the call: %rsi is the format and %rdx the name. The site is
 * reached both from the guarded block at 0x4715f7 and from an entry that skips it, so
 * the record gate above never sees these records; this filter is where the NULL name is
 * still in a register, next to the record in %rbp. */
static int nk_key_null_call(const ucontext_t *uc)
{
    uint64_t base = (uint64_t)(uintptr_t)(g_image ? g_image->base : 0);
    if (!base || (uint64_t)uc->uc_mcontext.gregs[REG_RSI] != base + (uint64_t)0x971601)
        return 0;
    /* Either argument zero is the anomaly: a real record has a name pointer and a
     * non-zero count, and "(null)|0" is exactly both of them zero. */
    return (uint64_t)uc->uc_mcontext.gregs[REG_RDX] == 0 ||
           (uint64_t)uc->uc_mcontext.gregs[REG_RCX] == 0;
}

static int nk_insert_failed(const ucontext_t *uc)
{
    return ((uint64_t)uc->uc_mcontext.gregs[REG_RBX] & 0xff) == 0;
}

/* ---- the stream read issuer at guest 0x5eeb98 -------------------------------
 *
 * The group loader's read request lives in an object whose request size is
 * [+0x3c], busy flag [+0x40], error flag [+0x21], file handle [+0x24], op
 * [+0x2c] and stream offset [+0x38] (measured from the disassembly of the
 * issuer at 0x5eeb30). The instruction at 0x5eeb98 increments [+0x40] just
 * before sceFiosFHRead; the poll helper at 0x5eebf0 clears [+0x3c] when the
 * read completes. A one-shot trap there names the object, and the timeout
 * report dumps its live fields, which is what decides whether a request is
 * still outstanding when the guest stops asking for bytes. It is opt-in
 * (P2_ISSUER_PROBE=1), samples once and then stays out of the way.
 */
static uintptr_t g_issuer_host;
static uint64_t g_issuer_obj;
static unsigned g_issuer_hits;
static uint8_t g_issuer_orig;

static int issuer_enabled(void)
{
    const char *v = getenv("P2_ISSUER_PROBE");
    return v && *v && *v != '0';
}

static void issuer_install(void)
{
    if (!issuer_enabled() || !g_image || g_issuer_host)
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)0x5eeb98;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return;
    g_issuer_orig = *(volatile uint8_t *)host;
    *(volatile uint8_t *)host = 0xcc;
    g_issuer_host = host;
    char line[192];
    snprintf(line, sizeof(line),
             "[issuer] probe armed at guest 0x5eeb98 (original byte 0x%02x): one sample\n",
             g_issuer_orig);
    write_str(line);
}

static void issuer_dump(uint64_t obj, const char *when);

/* One line for the trap: the object and the registers the issuer was called with. */
static void issuer_sample(const ucontext_t *uc)
{
    uint64_t obj = (uint64_t)uc->uc_mcontext.gregs[REG_RBX];
    g_issuer_obj = obj;
    char line[384];
    snprintf(line, sizeof(line),
             "[issuer] sample #%u tid %d: object 0x%llx, rdi 0x%llx rsi 0x%llx rdx 0x%llx, "
             "[rsp] 0x%llx\n",
             g_issuer_hits, (int)syscall(SYS_gettid), (unsigned long long)obj,
             (unsigned long long)uc->uc_mcontext.gregs[REG_RDI],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RSI],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RDX],
             (unsigned long long)(uc->uc_mcontext.gregs[REG_RSP] &&
                                          p2_hle_guest_pointer((uint64_t)uc->uc_mcontext.gregs[REG_RSP], 8)
                                      ? *(volatile uint64_t *)(uintptr_t)uc->uc_mcontext.gregs[REG_RSP]
                                      : 0));
    write_str(line);
    issuer_dump(obj, "at the sample");
}

/* The object's live fields. Called from the trap and from the timeout report, so the
 * two readings are the same code and cannot disagree about an offset. */
static void issuer_dump(uint64_t obj, const char *when)
{
    if (!obj || !p2_hle_guest_pointer(obj, 0x48)) {
        char line[160];
        snprintf(line, sizeof(line), "[issuer] object 0x%llx is not guest memory (%s)\n",
                 (unsigned long long)obj, when);
        write_str(line);
        return;
    }
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)obj;
    const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)obj;
    char line[320];
    snprintf(line, sizeof(line),
             "[issuer] %s: object 0x%llx error[+0x21] %u fh[+0x24] %u op[+0x2c] %u "
             "offset[+0x38] 0x%llx size[+0x3c] 0x%x busy[+0x40] %u\n",
             when, (unsigned long long)obj, b[0x21], w[0x24 / 4], w[0x2c / 4],
             (unsigned long long)w[0x38 / 4], w[0x3c / 4], w[0x40 / 4]);
    write_str(line);
    snprintf(line, sizeof(line),
             "[issuer]   raw +0x20: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
             w[0x20 / 4], w[0x24 / 4], w[0x28 / 4], w[0x2c / 4], w[0x30 / 4], w[0x34 / 4],
             w[0x38 / 4], w[0x3c / 4], w[0x40 / 4], w[0x44 / 4]);
    write_str(line);
}

static p2_nk_site g_nk[] = {
    /* The guard itself: ecx is the guest's own [record+0x14], and the branch it feeds
     * decides whether the `%s|%d` key is built at all. */
    {0x471601, 2, "record gate, [record+0x14] == 0", nk_kind_zero, -1, 0, 0, 0, 0, 0},
    /* The result of that key build (return address of the `call 0x371470` at 0x471636,
     * first instruction after it): the only way a key can name a null string, and the
     * only place the collision's presented key can come from. */
    {0x47163b, 3, "key built from a NULL name", nk_key_null, -1, 0, 0, 0, 0, 0},
    /* Every caller of the guest formatter that passes the key format, with its return
     * address, so the site that passes a NULL name is named rather than guessed. */
    {0x371470, 1, "key format caller", nk_key_format, -1, 0, 0, 0, 0, 0},
    /* The insert's result, sampled after the call (bl = [rbp-0x2c0]): the report is the
     * record whose key the registry already holds, which is the one that ends the run. */
    {0x47193b, 3, "insert reported a duplicate", nk_insert_failed, -1, 0, 0, 0, 0, 0},
    {0x471636, 5, "key built with a NULL name", nk_key_null_call, -1, 0, 0, 0, 0, 0},
};
#define P2_NK_SITES (sizeof(g_nk) / sizeof(g_nk[0]))

static void nullkey_report(unsigned site, const ucontext_t *uc);

static unsigned nullkey_max_reports(void)
{
    const char *v = getenv("P2_INT3_NULLKEY_MAX");
    unsigned n = v && *v ? (unsigned)strtoul(v, NULL, 0) : 4u;
    return n ? n : 4u;
}

/* How many records the filter may sample. Every sample costs two signals (the trap and
 * the single-step that re-arms it), and registration runs the site once per resource, so
 * an unbounded re-arm turns 14 000 records into 28 000 traps and perturbs the load. The
 * default samples the first records, which is what the filter exists to see; raise it
 * deliberately when a later record is the question. */
static unsigned nullkey_max_hits(void)
{
    const char *v = getenv("P2_INT3_NULLKEY_HITS");
    unsigned n = v && *v ? (unsigned)strtoul(v, NULL, 0) : 20000u;
    return n ? n : 20000u;
}

/* P2_INT3_NULLKEY_SITE=<n> arms one filter (0 = the record gate, 1 = the key result). */
static int nullkey_site_on(unsigned i)
{
    const char *v = getenv("P2_INT3_NULLKEY_SITE");
    if (!v || !*v)
        return 1;
    return (unsigned)strtoul(v, NULL, 0) == i;
}

static int nullkey_enabled(void)
{
    const char *v = getenv("P2_INT3_NULLKEY");
    if (v && *v == '0')
        return 0; /* explicit off */
    if (v && *v)
        return 1;
    /* Opt-in only. Arming during a P2_TRIE_DBG run patches one code byte per logged
     * line, and a measured debug run ended at exit 139 that way, so the debug switch
     * keeps its stable counts (no byte touched) and the probe needs its own switch. */
    const char *on = getenv("P2_INT3");
    if (!on || !*on || *on == '0')
        return 0;
    const char *only = getenv("P2_INT3_ONLY");
    return !(only && *only); /* P2_INT3_ONLY isolates the registry pair slots */
}

static void nk_install_one(unsigned i)
{
    p2_nk_site *s = &g_nk[i];
    if (!g_image || !nullkey_site_on(i))
        return;
    if (s->reports >= nullkey_max_reports() || s->hits >= nullkey_max_hits())
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)s->guest;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return;
    if (!s->host) {
        /* The bytes are logged before the trap is written, so a wrong boundary shows up
         * here instead of as a guest crash: the instruction the trap replaces and the
         * two instructions that follow it. */
        s->host = host;
        s->orig = *(volatile uint8_t *)host;
        const unsigned char *b = (const unsigned char *)host;
        char line[384];
        snprintf(line, sizeof(line),
                 "[gate] NULLKEY site %u guest 0x%llx: %.10s (original 0x%02x) | then %02x %02x %02x "
                 "%02x %02x %02x %02x %02x\n",
                 i, (unsigned long long)s->guest, s->what, s->orig, b[s->len], b[s->len + 1],
                 b[s->len + 2], b[s->len + 3], b[s->len + 4], b[s->len + 5], b[s->len + 6],
                 b[s->len + 7]);
        write_str(line);
    }
    if (*(volatile uint8_t *)host != 0xcc)
        *(volatile uint8_t *)host = 0xcc;
    s->live = 1;
}

static void nullkey_install(void)
{
    for (unsigned i = 0; i < P2_NK_SITES; i++)
        nk_install_one(i);
}

/* One sample per guest log line: the guest builds a key, logs it, then inserts it, so a
 * byte re-armed as the line is logged is at the next record's key build. One trap per
 * record, no single-step and no per-record re-arm, which is the only sampling this loop
 * tolerates (P2_INT3_NULLKEY_HITS explains what unbounded arming costs). */
void p2_int3_nullkey_rearm(void)
{
    nullkey_install();
}

void p2_int3_install(void)
{
    if (!g_image)
        return;
    /* The record gate has its own switch, so it can be sampled without the registry
     * pair slots, which perturb a 14 000-iteration loop far more. */
    if (nullkey_enabled())
        nullkey_install();
    /* Opt-in: P2_INT3=1 arms it. A probe that changes the run is not evidence, and
     * this one is still being brought up (see docs/BOOTLOG.md), so it never arms
     * under P2_TRIE_DBG alone. */
    issuer_install();
    const char *on = getenv("P2_INT3");
    if (!on || !*on || *on == '0')
        return;
    const char *only = getenv("P2_INT3_ONLY"); /* diagnostic: isolate one slot */
    int only_slot = only && *only ? atoi(only) : -1;
    for (unsigned p = 0; p < P2_INT3_PAIRS; p++) {
        if (only_slot < 0 || only_slot == (int)(p * 2))
            int3_install_one(kInt3Pairs[p].before, p * 2);
        if (only_slot < 0 || only_slot == (int)(p * 2 + 1))
            if (kInt3Pairs[p].before != kInt3Pairs[p].after)
            int3_install_one(kInt3Pairs[p].after, p * 2 + 1);
    }
    g_int3_count = P2_INT3_SITES;
    static int announced;
    if (!announced) {
        announced = 1;
        write_str("[gate] INT3 sample armed at the registry lookup and insert sites\n");
    }
}

static unsigned hit_reports(void)
{
    static unsigned n;
    return n++;
}

static int int3_is_site(uintptr_t at)
{
    for (unsigned slot = 0; slot < g_int3_count; slot++)
        if (g_int3[slot].host == at)
            return 1;
    return 0;
}

/* Diagnostics only: if the process aborts, say where. A stack-protector failure in
 * guest code and one in our own code look identical on stderr otherwise. */
/* Walk the interrupted frame chain from the signal context: [rbp] is the next frame,
 * [rbp+8] the return address. Only reads plus dladdr, so it is safe to call here. */
static void abort_chain(ucontext_t *uc)
{
    unsigned long long rbp = (unsigned long long)uc->uc_mcontext.gregs[REG_RBP];
    char line[256];
    for (int i = 0; i < 14 && rbp > 0x1000 && (rbp & 7) == 0; i++) {
        unsigned long long next = *(volatile unsigned long long *)rbp;
        unsigned long long ret = *(volatile unsigned long long *)(rbp + 8);
        if (!ret)
            break;
        Dl_info info;
        memset(&info, 0, sizeof(info));
        dladdr((void *)(uintptr_t)ret, &info);
        snprintf(line, sizeof(line), "[gate]   #%d 0x%llx %s+0x%llx\n", i, ret,
                 info.dli_sname ? info.dli_sname : (info.dli_fname ? info.dli_fname : "?"),
                 (unsigned long long)(info.dli_saddr ? (char *)ret - (char *)info.dli_saddr : 0));
        write_str(line);
        if (next <= rbp)
            break;
        rbp = next;
    }
}

/* P2_NO_STACK_PROTECTOR: a signal handler is entered with whatever FS the
 * interrupted code had, and it restores the host's base partway through, so a
 * canary read in the prologue would be compared against a different FS base in
 * the epilogue (measured 2026-12-06 (dl): a SIGABRT arriving from guest code made
 * this handler's own canary "fail" and turned every report into exit 134). */
P2_NO_STACK_PROTECTOR static void abort_report(int sig, siginfo_t *si, void *ctx)
{
    (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    /* This handler runs libc (snprintf, write) and may be entered straight from guest
     * code, so put glibc's TLS base back first: with the guest FS installed the first
     * TLS read lands at 0x308 and the report turns into a SIGSEGV at that address. */
    restore_host_fs();
    char line[192];
    unsigned long long rip = (unsigned long long)uc->uc_mcontext.gregs[REG_RIP];
    Dl_info info;
    memset(&info, 0, sizeof(info));
    dladdr((void *)(uintptr_t)rip, &info);
    snprintf(line, sizeof(line),
             "[gate] SIGABRT sig %d tid %d at host 0x%llx (base 0x%llx, in %s) rsp 0x%llx rbp 0x%llx\n",
             sig, (int)syscall(SYS_gettid), rip, (unsigned long long)(g_image ? g_image->base : 0),
             info.dli_fname ? info.dli_fname : "?", 
             (unsigned long long)uc->uc_mcontext.gregs[REG_RSP],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RBP]);
    write_str(line);
    if (g_run_ended) {
        /* The harness has already reported the run's stop (the timeout) and is
         * taking the process apart while guest threads still execute; an abort from
         * one of them is teardown, not the run's stop. Measured (dr): between one and
         * three of a dozen 12 s runs ended here with status 134 after that report,
         * from an [eh] chain inside guest code, and the process then reported a crash
         * that never was the reason the run ended. Late aborts exit 0 like any other
         * late fault. */
        write_str("[boot] a guest thread aborted while the harness was ending the run; the run's "
                  "stop is the timeout above\n");
        _exit(0);
    }
    /* An abort that follows an uncaught guest exception still has the guest frames on
     * the stack; the unwinder can name them, where the frame-pointer walk above cannot
     * cross the C++ frames. */
    p2_ehexcept_report_termination();
    abort_chain(uc);
    _exit(128 + sig);
}

/* A sample that ends the run: dump the site's arguments, the caller frame and any
 * ASCII the register operands point at, then _exit. Only reachable with
 * P2_INT3_DUMP=1, so no default or P2_TRIE_DBG run can take it. */
static void int3_dump(int slot, ucontext_t *uc)
{
    static const char *names[] = {"lookup A", "lookup A+", "lookup B", "lookup B+", "insert", "insert+"};
    char line[512];
    unsigned long long base = (unsigned long long)(g_image ? g_image->base : 0);
    unsigned long long regs[9];
    static const int order[9] = {REG_RAX, REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9, REG_RBX,
                                 REG_RBP};
    for (int i = 0; i < 9; i++)
        regs[i] = (unsigned long long)uc->uc_mcontext.gregs[order[i]];
    snprintf(line, sizeof(line),
             "[gate] INT3 DUMP %s (slot %d) tid %d rax 0x%llx rdi 0x%llx rsi 0x%llx rdx 0x%llx rcx 0x%llx "
             "r8 0x%llx r9 0x%llx rbx 0x%llx rbp 0x%llx rsp 0x%llx\n",
             names[slot], slot, (int)syscall(SYS_gettid), regs[0], regs[1], regs[2], regs[3], regs[4],
             regs[5], regs[6], regs[7], regs[8],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RSP]);
    write_str(line);
    /* Anything the argument registers point at inside the image, as text. */
    for (int i = 0; i < 6; i++) {
        unsigned long long v = regs[i + 1];
        int in_image = v >= base && v <= base + 0x900000;
        int in_heap = v >= 0x555000000000ull && v <= 0x556000000000ull;
        if (!in_image && !in_heap)
            continue;
        const char *q = (const char *)(uintptr_t)v;
        if (!isprint((unsigned char)q[0]))
            continue;
        char text[161];
        int n = 0;
        while (n < 160 && (unsigned char)q[n] >= 0x20 && (unsigned char)q[n] < 0x7f) {
            text[n] = q[n];
            n++;
        }
        text[n] = 0;
        snprintf(line, sizeof(line), "[gate]   arg%d 0x%llx -> \"%s\"\n", i, v, text);
        write_str(line);
    }
    /* The caller frame: the registry object and the key live in it. */
    unsigned long long rbp = regs[8];
    for (int i = 0; i < 48; i++) {
        long off = -0x2c0 + i * 8;
        unsigned long long v = 0;
        if (rbp > 0x1000)
            v = *(volatile unsigned long long *)(uintptr_t)(rbp + off);
        char tail[176];
        tail[0] = 0;
        int in_image = v >= base && v <= base + 0x900000;
        int in_heap = v >= 0x555000000000ull && v <= 0x556000000000ull;
        if (in_image || in_heap) {
            const char *q = (const char *)(uintptr_t)v;
            int n = 0;
            while (n < 150 && (unsigned char)q[n] >= 0x20 && (unsigned char)q[n] < 0x7f) {
                tail[n] = q[n];
                n++;
            }
            tail[n] = 0;
            if (n < 4)
                tail[0] = 0;
        }
        snprintf(line, sizeof(line), "[gate]   [rbp%+ld] = 0x%llx %s\n", off, v, tail);
        write_str(line);
    }
    _exit(7);
}

static int int3_handle(int sig, ucontext_t *uc, unsigned long long ip)
{
    if (sig != SIGTRAP)
        return 0;
    /* The issuer probe is one-shot and independent of the registry probes: put the
     * original byte back, resume at the instruction itself, and record the object. */
    if (g_issuer_host && (uintptr_t)ip - 1 == g_issuer_host) {
        uintptr_t at = (uintptr_t)ip - 1;
        *(volatile uint8_t *)at = g_issuer_orig;
        uc->uc_mcontext.gregs[REG_RIP] = (greg_t)at;
        uint64_t guest_fs = fs_get();
        restore_host_fs();
        issuer_sample(uc);
        g_issuer_hits++;
        fs_set(guest_fs);
        g_issuer_host = 0; /* sampled once; no re-arm, so the guest runs untouched */
        return 1;
    }
    if (!g_int3_count) {
        unsigned live = 0;
        for (unsigned i = 0; i < P2_NK_SITES; i++)
            live |= (unsigned)g_nk[i].live;
        if (!live)
            return 0;
    }

    uintptr_t at = (uintptr_t)ip - 1; /* int3 leaves the address of its own byte + 1 */
    for (unsigned i = 0; i < P2_NK_SITES; i++) {
        p2_nk_site *s = &g_nk[i];
        if (!s->live || at != s->host)
            continue;
        int match = !s->match || s->match(uc); /* read guest state before restoring */
        *(volatile uint8_t *)at = s->orig;     /* the guest's own byte before it runs */
        uc->uc_mcontext.gregs[REG_RIP] = (greg_t)at;
        s->live = 0; /* one sample; the log hook arms the next one */
        s->hits++;
        if (match && s->reports < nullkey_max_reports()) {
            /* Only the reporting branch talks to libc, so only it switches FS. */
            uint64_t guest_fs = fs_get();
            s->reports++;
            restore_host_fs();
            nullkey_report(i, uc);
            fs_set(guest_fs);
        }
        /* Ping-pong: arm the partner, never this instruction. The pair (0x471636 the key
         * call, 0x47163b its return) then samples every record without re-arming the byte
         * the guest is about to execute. */
        if (s->partner >= 0)
            nk_install_one((unsigned)s->partner);
        return 1;
    }

    unsigned hit = g_int3_count;
    for (unsigned slot = 0; slot < g_int3_count; slot++)
        if (g_int3[slot].host == at) {
            hit = slot;
            break;
        }
    /* No libc call may run with the guest's TLS installed: every snprintf/write below
     * is host code. The guest's FS base is captured here and restored before the
     * handler returns, so the resumed guest sees exactly the FS it was interrupted
     * with; logging first and switching later is what turned this into
     * "SIGSEGV address 0x308 in __write" (measured 2026-12-05). */
    uint64_t guest_fs = fs_get();
    restore_host_fs();
    {
        stack_t cur;
        memset(&cur, 0, sizeof(cur));
        sigaltstack(NULL, &cur);
        char line[224];
        snprintf(line, sizeof(line), "[gate] SIGTRAP tid %d altstack %s rsp 0x%llx\n",
                 (int)syscall(SYS_gettid), cur.ss_flags & SS_DISABLE ? "MISSING" : "ok",
                 (unsigned long long)uc->uc_mcontext.gregs[REG_RSP]);
        write_str(line);
    }
    const char *quiet = getenv("P2_INT3_QUIET");
    int quiet_hits = quiet && *quiet && *quiet != '0';
    if (!quiet_hits && hit_reports() < 12) {
        char line[256];
        snprintf(line, sizeof(line), "[gate] SIGTRAP at guest 0x%llx (site? %d)\n",
                 (unsigned long long)(at - (uintptr_t)(g_image ? g_image->base : 0)),
                 int3_is_site(at));
        write_str(line);
    }
    if (hit == g_int3_count) {
        fs_set(guest_fs); /* not one of our sites: leave the guest's TLS alone */
        return 0;
    }
    for (unsigned slot = 0; slot < g_int3_count; slot++) {
        if (g_int3[slot].host != at)
            continue;
        unsigned pair = slot / 2, side = slot % 2;
        /* FS ownership: everything below this line that talks to libc (snprintf,
         * write, sigaltstack) is host code and needs glibc's TLS. The guest's base is
         * captured first and put back before the handler returns, so the resumed
         * guest sees exactly the FS it was interrupted with. Leaving the guest FS in
         * place while logging is what produced "SIGSEGV address 0x308" inside
         * __write (measured 2026-12-05). */
        *(volatile uint8_t *)at = g_int3[slot].orig;
        /* int3 pushed the address of the following byte; the original instruction
         * has not run yet, so the guest resumes exactly at the site. No single step
         * and no second trap: the guest's stack, registers and timing are the ones
         * it would have had without the sample. */
        uc->uc_mcontext.gregs[REG_RIP] = (greg_t)at;
        if (side == 0) {
            static const int regs[12] = {REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9, REG_RAX,
                                         REG_RBX, REG_RBP, REG_R12, REG_R13, REG_R14};
            for (int i = 0; i < 12; i++)
                g_int3_pending[pair][i] = (uint64_t)uc->uc_mcontext.gregs[regs[i]];
            g_int3[slot].hits++;
        }
        /* A site whose before and after are the same instruction cannot report on a
         * second trap, so report here. */
        int single = kInt3Pairs[pair].before == kInt3Pairs[pair].after;
        const char *d = getenv("P2_INT3_DUMP");
        if (d && *d && *d != '0') {
            int3_dump(slot, uc);
        } else if ((side == 1 || single) && !quiet_hits) {
            int3_report(pair, slot, uc);
        }
        fs_set(guest_fs); /* the guest resumes on its own TLS */
        return 1;
    }
    return 0;
}

static void int3_text(uint64_t ptr, char *out, size_t cap)
{
    out[0] = 0;
    if (!ptr || !p2_hle_guest_pointer(ptr, 1))
        return;
    const unsigned char *b = (const unsigned char *)(uintptr_t)ptr;
    size_t k = 0;
    for (; k + 1 < cap && k < 48; k++) {
        unsigned char ch = b[k];
        if (!ch)
            break;
        out[k] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
    }
    out[k] = 0;
}

/* Bytes at a pointer as text plus its length, so a key can be named instead of
 * described as "a pointer". Printable ASCII only, up to 200 bytes. */
static size_t int3_str(uint64_t ptr, char *out, size_t cap)
{
    out[0] = 0;
    if (ptr < 0x10000 || cap < 8)
        return 0;
    /* The mapping the HLE already validates, byte by byte: a hardcoded heap range refused
     * a real name at 0x5619e81f0300 (2026-12-05), which is why the record dump showed
     * sizes but no text. Every byte is checked, so a register value pointing at a
     * half-mapped region ends the string instead of faulting in the handler. */
    const unsigned char *b = (const unsigned char *)(uintptr_t)ptr;
    size_t n = 0;
    while (n + 1 < cap && n < 200) {
        if (!p2_hle_guest_pointer(ptr + (uint64_t)n, 1))
            break;
        unsigned char c = b[n];
        if (c < 0x20 || c >= 0x7f)
            break;
        out[n] = (char)c;
        n++;
    }
    out[n] = 0;
    return n;
}

/* A record that takes the skip edge: its member is zero, so the first key is not
 * built and the name the key would have carried is never read. Everything below is
 * a read of guest memory through the existing mapping check, printed in guest terms. */
static void nullkey_report(unsigned site, const ucontext_t *uc)
{
    uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t record = 0;
    char line[640];
    if (rbp && p2_hle_guest_pointer(rbp - 0x2f0, 8))
        record = *(volatile uint64_t *)(uintptr_t)(rbp - 0x2f0);
    unsigned m14 = 0, m18 = 0;
    if (record && p2_hle_guest_pointer(record + 0x14, 8)) {
        m14 = *(volatile uint32_t *)(uintptr_t)(record + 0x14);
        m18 = *(volatile uint32_t *)(uintptr_t)(record + 0x18);
    }
    /* The return address at [rsp] is the caller of the interrupted function, which is
     * what a call-site filter needs when the frame chain is not trustworthy. */
    uint64_t rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    uint64_t ret = 0;
    if (rsp && p2_hle_guest_pointer(rsp, 8))
        ret = *(volatile uint64_t *)(uintptr_t)rsp;
    char caller[160];
    p2_guest_label(g_image, ret, caller, sizeof(caller));
    snprintf(line, sizeof(line),
             "[gate] NULLKEY %s #%u (site %u) tid %ld: record 0x%llx, [record+0x14] = %u, "
             "[record+0x18] = %u, rdi 0x%llx rsi 0x%llx rdx 0x%llx rcx 0x%llx, rbp 0x%llx, "
             "ret [rsp] 0x%llx (%s), hits %u\n",
             g_nk[site].what, g_nk[site].reports, site, (long)syscall(SYS_gettid),
             (unsigned long long)record, m14, m18,
             (unsigned long long)uc->uc_mcontext.gregs[REG_RDI],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RSI],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RDX],
             (unsigned long long)uc->uc_mcontext.gregs[REG_RCX], (unsigned long long)rbp,
             (unsigned long long)ret, caller, g_nk[site].hits);
    write_str(line);
    /* The name's two sources. The record's own string is at -0x168; when it is empty,
     * 0x47145f rebuilds it from [[r12]+0x40] through the temporaries at -0x210 and
     * -0x1e8. All three are dumped raw, because a moved-from object (large capacity,
     * NULL data) is the shape that formats as "(null)" and it is invisible otherwise. */
    if (rbp && p2_hle_guest_pointer(rbp - 0x210, 0x50)) {
        static const struct { long off; const char *what; } slots[] = {
            {-0x168, "name   "}, {-0x1e0, "rebuild"}, {-0x208, "source "},
        };
        for (int i = 0; i < 3; i++) {
            long off = slots[i].off;
            uint64_t d = *(volatile uint64_t *)(uintptr_t)(rbp + off);
            uint64_t sz = *(volatile uint64_t *)(uintptr_t)(rbp + off + 0x10);
            uint64_t cap = *(volatile uint64_t *)(uintptr_t)(rbp + off + 0x18);
            char txt[208];
            size_t n = int3_str(cap < 0x10 ? (uint64_t)(rbp + off) : d, txt, sizeof(txt));
            snprintf(line, sizeof(line),
                     "[gate]   %s [rbp%+ld] data 0x%llx size %llu cap 0x%llx%s%.80s\n",
                     slots[i].what, off, (unsigned long long)d, (unsigned long long)sz,
                     (unsigned long long)cap, n >= 2 ? " \"" : "", n >= 2 ? txt : "");
            write_str(line);
        }
    }
    {
        uint64_t r12v = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
        uint64_t obj = 0, nm = 0;
        if (r12v && p2_hle_guest_pointer(r12v, 8))
            obj = *(volatile uint64_t *)(uintptr_t)r12v;
        if (obj && p2_hle_guest_pointer(obj + 0x40, 8))
            nm = *(volatile uint64_t *)(uintptr_t)(obj + 0x40);
        char txt[208];
        size_t n = int3_str(nm, txt, sizeof(txt));
        snprintf(line, sizeof(line),
                 "[gate]   r12 0x%llx [r12] 0x%llx [[r12]+0x40] 0x%llx%s%.80s\n",
                 (unsigned long long)r12v, (unsigned long long)obj, (unsigned long long)nm,
                 n >= 2 ? " \"" : "", n >= 2 ? txt : "");
        write_str(line);
    }
    /* The record itself, then every member that points at text: a record whose name
     * field is NULL is distinguishable from one whose name field points at nothing
     * printable, which is the difference between "never set" and "set wrong". */
    if (record && p2_hle_guest_pointer(record, 0x60)) {
        for (int i = 0; i < 6; i++) {
            const unsigned char *p = (const unsigned char *)(uintptr_t)(record + (uint64_t)i * 16);
            char ascii[17];
            for (int k = 0; k < 16; k++)
                ascii[k] = (p[k] >= 0x20 && p[k] < 0x7f) ? (char)p[k] : '.';
            ascii[16] = 0;
            snprintf(line, sizeof(line), "[gate]   record+0x%02x %016llx%016llx  %.16s\n",
                     i * 16, (unsigned long long)((const uint64_t *)(const void *)p)[0],
                     (unsigned long long)((const uint64_t *)(const void *)p)[1], ascii);
            write_str(line);
        }
        for (int i = 0; i < 12; i++) {
            uint64_t v = ((const uint64_t *)(const void *)(uintptr_t)record)[i];
            char txt[208];
            size_t n = int3_str(v, txt, sizeof(txt));
            if (n < 3)
                continue;
            snprintf(line, sizeof(line), "[gate]   record+0x%02x -> 0x%llx \"%.150s\"\n",
                     i * 8, (unsigned long long)v, txt);
            write_str(line);
        }
    }
    /* The std::string-shaped object the key's %s is read from: data at -0x168, size at
     * -0x158, capacity at -0x150. A NULL data pointer with capacity >= 0x10 is the
     * moved-from shape; capacity < 0x10 means the SSO buffer at the same address is
     * what %s would read, so both are shown. */
    if (rbp && p2_hle_guest_pointer(rbp - 0x168, 0x30)) {
        uint64_t d = *(volatile uint64_t *)(uintptr_t)(rbp - 0x168);
        uint64_t len = *(volatile uint64_t *)(uintptr_t)(rbp - 0x158);
        uint64_t cap = *(volatile uint64_t *)(uintptr_t)(rbp - 0x150);
        char txt[208];
        size_t n = int3_str(d, txt, sizeof(txt));
        snprintf(line, sizeof(line),
                 "[gate]   name [rbp-0x168] data 0x%llx size %llu cap 0x%llx%s%s\n",
                 (unsigned long long)d, (unsigned long long)len, (unsigned long long)cap,
                 d ? "" : " (NULL data)", n >= 3 ? " ->" : "");
        write_str(line);
        if (n >= 3) {
            snprintf(line, sizeof(line), "[gate]     \"%.150s\"\n", txt);
            write_str(line);
        }
        const unsigned char *b = (const unsigned char *)(uintptr_t)(rbp - 0x168);
        for (int i = 0; i < 3; i++) {
            char ascii[17];
            for (int k = 0; k < 16; k++)
                ascii[k] = (b[i * 16 + k] >= 0x20 && b[i * 16 + k] < 0x7f) ? (char)b[i * 16 + k] : '.';
            ascii[16] = 0;
            snprintf(line, sizeof(line), "[gate]   name+0x%02x %016llx%016llx  %.16s\n", i * 16,
                     (unsigned long long)((const uint64_t *)(const void *)(b + i * 16))[0],
                     (unsigned long long)((const uint64_t *)(const void *)(b + i * 16))[1], ascii);
            write_str(line);
        }
    }
    /* Both key buffers the two inserts use, as text: the one this branch skipped and
     * the one it goes on to build. */
    if (rbp && p2_hle_guest_pointer(rbp - 0x238, 1)) {
        char txt[208];
        size_t n = int3_str(rbp - 0x238, txt, sizeof(txt));
        snprintf(line, sizeof(line), "[gate]   key A [rbp-0x238] \"%.150s\"\n", n ? txt : "");
        write_str(line);
    }
    if (rbp && p2_hle_guest_pointer(rbp - 0x260, 1)) {
        char txt[208];
        size_t n = int3_str(rbp - 0x260, txt, sizeof(txt));
        snprintf(line, sizeof(line), "[gate]   key B [rbp-0x260] \"%.150s\"\n", n ? txt : "");
        write_str(line);
    }
    /* The key object the insert call receives (%rcx at 0x471930 is lea rcx,[rbp-0x290]). */
    if (rbp && p2_hle_guest_pointer(rbp - 0x290, 1)) {
        char txt[208];
        size_t n = int3_str(rbp - 0x290, txt, sizeof(txt));
        snprintf(line, sizeof(line), "[gate]   key C [rbp-0x290] \"%.150s\"\n", n ? txt : "");
        write_str(line);
    }
    /* The frame window, every slot with any text it points at: which local holds the
     * key, and which holds the name the key was built from, without guessing offsets. */
    if (rbp && p2_hle_guest_pointer(rbp - 0x320, 0x160)) {
        for (int i = 0; i < 40; i++) {
            long off = -0x320 + i * 8;
            uint64_t v = *(volatile uint64_t *)(uintptr_t)(rbp + off);
            char txt[208];
            size_t n = int3_str(v, txt, sizeof(txt));
            if (n < 3)
                continue;
            snprintf(line, sizeof(line), "[gate]   [rbp%+ld] 0x%llx \"%.120s\"\n", off,
                     (unsigned long long)v, txt);
            write_str(line);
        }
    }
    /* The code that got here, in guest terms: each frame's return address is labelled
     * by the loader segment it sits in, so the caller chain names itself. */
    {
        char lbl[128];
        uint64_t fp = rbp;
        write_str("[gate]   guest frames:");
        for (int depth = 0; depth < 8 && fp && p2_hle_guest_pointer(fp, 16); depth++) {
            uint64_t ret = *(volatile uint64_t *)(uintptr_t)(fp + 8);
            uint64_t nxt = *(volatile uint64_t *)(uintptr_t)fp;
            p2_guest_label(g_image, ret, lbl, sizeof(lbl));
            snprintf(line, sizeof(line), " [%d] 0x%llx(%s)", depth, (unsigned long long)ret, lbl);
            write_str(line);
            if (!nxt || nxt <= fp)
                break;
            fp = nxt;
        }
        write_str("\n");
    }
    /* Where the zero edge goes: the second key build, whose %d is [record+0x18]. */
    if (g_image) {
        const unsigned char *p = (const unsigned char *)((uintptr_t)g_image->base + (uintptr_t)0x47172d);
        snprintf(line, sizeof(line),
                 "[gate]   skip 0x47172d: %02x %02x %02x %02x %02x %02x %02x (mov rax,[rbp-0x2f0]; "
                 "mov ecx,[rax+0x18]; test ecx,ecx)\n",
                 p[0], p[1], p[2], p[3], p[4], p[5], p[6]);
        write_str(line);
    }
}

static void int3_report(unsigned pair, unsigned slot, const ucontext_t *uc)
{
    (void)slot;
    uint64_t ret = (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
    uint64_t bl = (uint64_t)uc->uc_mcontext.gregs[REG_RBX] & 0xff;
    /* The insert reports success in %bl, the lookups in %rax: a miss is the value
     * this whole sample is looking for. */
    int failed = (pair == 2) ? (bl == 0) : (ret == 0);
    if (!failed && g_int3_printed[pair] >= 2)
        return;
    if (g_int3_printed[pair] >= 6)
        return;
    g_int3_printed[pair]++;
    char t0[56], t1[56], t2[56];
    int3_text(g_int3_pending[pair][0], t0, sizeof(t0));
    int3_text(g_int3_pending[pair][1], t1, sizeof(t1));
    int3_text(g_int3_pending[pair][2], t2, sizeof(t2));
    char line[640];
    snprintf(line, sizeof(line),
             "[gate] INT3 %s #%u thread %ld (operands from the site before the call): "
             "ret 0x%llx bl 0x%llx | rdi 0x%llx rsi 0x%llx rdx 0x%llx "
             "rcx 0x%llx r8 0x%llx r9 0x%llx rax 0x%llx rbx 0x%llx rbp 0x%llx\n",
             kInt3Pairs[pair].what, g_int3_printed[pair], (long)syscall(SYS_gettid),
             (unsigned long long)ret, (unsigned long long)bl,
             (unsigned long long)g_int3_pending[pair][0], (unsigned long long)g_int3_pending[pair][1],
             (unsigned long long)g_int3_pending[pair][2], (unsigned long long)g_int3_pending[pair][3],
             (unsigned long long)g_int3_pending[pair][4], (unsigned long long)g_int3_pending[pair][5],
             (unsigned long long)g_int3_pending[pair][6], (unsigned long long)g_int3_pending[pair][7],
             (unsigned long long)g_int3_pending[pair][8]);
    write_str(line);
    snprintf(line, sizeof(line), "[gate]   key? rdi \"%s\" rsi \"%s\" rdx \"%s\"\n", t0, t1, t2);
    write_str(line);
    /* The key itself: the argument registers hold pointers, so read the bytes they
     * point at, with the length, so the key is named rather than described. */
    {
        /* Before-site values: after the call %rcx/%rdi hold whatever the callee left,
         * which is why an earlier attempt dumped guest instructions as "the key". */
        for (int i = 0; i < 6; i++) {
            uint64_t v = g_int3_pending[pair][i];
            char txt[208];
            size_t n = int3_str(v, txt, sizeof(txt));
            if (n < 3)
                continue;
            snprintf(line, sizeof(line), "[gate]   arg%d 0x%llx len %zu \"%.200s\"\n", i,
                     (unsigned long long)v, n, txt);
            write_str(line);
        }
    }
    /* Raw hex of the places the key can be: the key object the caller points at
     * (%rcx), the out-parameter (%rdi) and the caller's frame window. Hex, not text,
     * so two records can be compared byte by byte. */
    if (pair >= 2) {
        /* pending[]: 0 = rdi, 1 = rsi, 3 = rcx, 8 = rbp. The insert's key object is the
         * fourth argument (%rcx); a compare's two operands are %rdi and %rsi. */
        int region[3];
        region[0] = (pair == 2) ? 3 : 0;
        region[1] = (pair == 2) ? 0 : 1;
        region[2] = -1;
        for (int r = 0; r < 3; r++) {
            uint64_t at = r < 2 ? g_int3_pending[pair][region[r]]
                                : g_int3_pending[pair][8] - 0x2c0;
            for (int line_no = 0; line_no < 4; line_no++) {
                uint64_t a = at + (uint64_t)line_no * 16;
                if (a < 0x10000)
                    continue;
                const unsigned char *hx = (const unsigned char *)(uintptr_t)a;
                char txt[18];
                for (int k = 0; k < 16; k++)
                    txt[k] = (hx[k] >= 0x20 && hx[k] < 0x7f) ? (char)hx[k] : '.';
                txt[16] = 0;
                snprintf(line, sizeof(line),
                         "[gate]   hex %s+0x%x %016llx%016llx  %.16s\n",
                         r < 2 ? (r ? "rdi" : "rcx") : "rbp-2c0", line_no * 16,
                         (unsigned long long)(((const uint64_t *)(const void *)hx)[0]),
                         (unsigned long long)(((const uint64_t *)(const void *)hx)[1]), txt);
                write_str(line);
            }
        }
    }
    /* The caller frame, where a std::string key lives: length, capacity, data. */
    {
        uint64_t rbp = g_int3_pending[pair][8];
        for (int i = 0; i < 20; i++) {
            long off = -0x2d0 + i * 8;
            uint64_t v = 0;
            if (rbp > 0x1000)
                v = *(volatile uint64_t *)(uintptr_t)(rbp + off);
            char txt[208];
            size_t n = int3_str(v, txt, sizeof(txt));
            snprintf(line, sizeof(line), "[gate]   [rbp%+ld] = 0x%llx %s%.150s\n", off,
                     (unsigned long long)v, n >= 3 ? "\"" : "", n >= 3 ? txt : "");
            write_str(line);
        }
    }
}

/* P2_NO_STACK_PROTECTOR: a signal handler is entered with whatever FS the
 * interrupted code had, and it restores the host's base partway through, so a
 * canary read in the prologue would be compared against a different FS base in
 * the epilogue (measured 2026-12-06 (dl): a SIGABRT arriving from guest code made
 * this handler's own canary "fail" and turned every report into exit 134). */
/* ---- address-precise guest breakpoints (P2_BREAK_GUEST=<hex>,<hex>,...) --------
 * A one-byte INT3 at an exact guest address. The trap restores the original byte and
 * points the guest back at the same address, so the function runs normally. By default the
 * probe disarms after one signal; P2_BREAK_HIT_CAP=N single-steps the original instruction,
 * re-arms and reports up to N hits per address. This is what a page probe cannot give: the
 * fetch probe reports the first execution anywhere in a 4 KiB page, which cannot distinguish
 * "the function ran" from "a neighbour on the same page ran". Addresses are guest offsets
 * from the image base or biased guest addresses, the same spaces P2_CODE_PROBE accepts. */
#define P2_BREAK_MAX 6
#define P2_BREAK_HIT_CAP_MAX 1024u
static struct {
    uintptr_t host;
    unsigned char orig;
    unsigned hits;
    int stepping;
    long step_tid;
} g_brk[P2_BREAK_MAX];
static int g_brk_armed;
static unsigned g_brk_hit_cap = 1;

unsigned p2_break_hit_cap(const char *text)
{
    if (!text || !*text)
        return 1;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++)
        if (!isdigit(*p))
            return 1;
    char *end = NULL;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || end == text || *end || value == 0)
        return 1;
    return value > P2_BREAK_HIT_CAP_MAX ? P2_BREAK_HIT_CAP_MAX : (unsigned)value;
}

/* The rax each armed address was entered with on its first trapped hit, kept after that trap has fired.
 * A module probe cannot call guest code from the present path, so a value the guest computes
 * at a known instruction (the engine object at `0x402ed024`) is handed over from here instead
 * of being guessed or re-derived with a lookup the probe cannot run. Read-only: the table is
 * filled from the register state the trap already captures. */
static volatile uintptr_t g_brk_seen_addr[P2_BREAK_MAX];
static volatile unsigned long long g_brk_seen_rax[P2_BREAK_MAX];
static volatile unsigned long long g_brk_seen_rdi[P2_BREAK_MAX];

unsigned long long p2_break_rax_at(unsigned long long guest)
{
    for (int i = 0; i < P2_BREAK_MAX; i++)
        if (g_brk_seen_addr[i] == (uintptr_t)guest)
            return g_brk_seen_rax[i];
    return 0;
}

unsigned long long p2_break_rdi_at(unsigned long long guest)
{
    for (int i = 0; i < P2_BREAK_MAX; i++)
        if (g_brk_seen_addr[i] == (uintptr_t)guest)
            return g_brk_seen_rdi[i];
    return 0;
}

/* ---- chooser probe (P2_CHOOSER=1) ----------------------------------------------
 * The screen chooser 0x40806f90 builds a candidate vector with 0x408070e0 and then walks
 * it, testing each 0x68-byte entry. A per-call-site breakpoint can only show the first
 * entry, and the vector does not exist before the collector returns, so the probe arms
 * one INT3 on the instruction after that call (0x40806fc7) and dumps every entry there:
 * address, the two gating qword pairs, both predicate pointers, and the screen object's
 * vtable, which is what names the screen a candidate would select. */
#define P2_CHOOSER_GUEST 0x806fc7ull
static uintptr_t g_chs_host;
static unsigned char g_chs_orig;
static int g_chs_step;   /* the guest is inside the single instruction we un-hooked */
static unsigned g_chs_dumps;
/* A cap that only stops the probe from perturbing the loop forever. The dump is now
 * change-driven, so a screen switch after the load is still reported (2026-12-11 (en)). */
#define P2_CHOOSER_DUMPS 4000

static void p2_chooser_arm(void)
{
    if (!g_image || g_chs_host)
        return;
    const char *e = getenv("P2_CHOOSER");
    if (!e || !*e || *e == '0')
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)P2_CHOOSER_GUEST;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (!p2_hle_guest_pointer(host, 1) ||
        mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        char line[192];
        snprintf(line, sizeof(line), "[trace] chooser NOT armed at guest 0x%llx: %s\n",
                 (unsigned long long)P2_CHOOSER_GUEST, errno ? strerror(errno) : "not guest memory");
        fputs(line, stderr);
        return;
    }
    g_chs_orig = *(volatile unsigned char *)host;
    *(volatile unsigned char *)host = 0xcc;
    g_chs_host = host;
    char line[192];
    snprintf(line, sizeof(line), "[trace] chooser probe armed at guest 0x%llx (original 0x%02x)\n",
             (unsigned long long)P2_CHOOSER_GUEST, g_chs_orig);
    fputs(line, stderr);
    fflush(NULL);
}

/* The router base the chooser walk read, kept for the gate-site probe: the gate call site
 * (`0x403000da`) holds the switch, not the router, and the router is only in `r15` inside
 * `0x40806f90` (2026-12-11 (eo)). */
static volatile uint64_t g_chs_router;

static uint64_t chs_qword(uint64_t at)
{
    uint64_t v = 0;
    if (p2_hle_guest_pointer(at, 8))
        memcpy(&v, (const void *)(uintptr_t)at, sizeof(v));
    return v;
}

/* Dump the candidate vector the chooser is about to walk. Every bound is validated
 * through p2_hle_guest_pointer: a truncated read here must not end the run. */
static void p2_chooser_dump(ucontext_t *uc)
{
    uint64_t rbp = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t router = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R15];
    g_chs_router = router;
    uint64_t begin = chs_qword(rbp - 0x48);
    uint64_t end = chs_qword(rbp - 0x40);
    char line[320];
    unsigned cur = 0;
    if (p2_hle_guest_pointer(router + 0x78, 4))
        memcpy(&cur, (const void *)(uintptr_t)(router + 0x78), sizeof(cur));
    uint64_t table = chs_qword(router + 0x30);
    snprintf(line, sizeof(line),
             "[chooser] router=0x%llx current=%u table=0x%llx begin=0x%llx end=0x%llx "
             "policy g50=0x%llx g60=0x%llx fn70=0x%llx sf48fn=0x%llx sf48ctx=0x%llx "
             "g38=0x%llx g40=0x%llx\n",
             (unsigned long long)router, cur, (unsigned long long)table,
             (unsigned long long)begin, (unsigned long long)end,
             (unsigned long long)chs_qword(router + 0x50),
             (unsigned long long)chs_qword(router + 0x60),
             (unsigned long long)chs_qword(router + 0x70),
             /* `router+0x70` is the std::function trampoline `0x4080b8a0`, which jumps to
              * `[0x48+8]([0x48+0x18] + [0x48+0x10])`: the real chooser policy and its context object
              * (2026-12-11 (en)). */
             (unsigned long long)chs_qword(router + 0x48 + 8),
             (unsigned long long)chs_qword(router + 0x48 + 0x18),
             (unsigned long long)chs_qword(router + 0x38),
             (unsigned long long)chs_qword(router + 0x40));
    write_str(line);
    {
        /* Was a transition ever registered for any source screen? The table's first
         * 0x20-byte list is watched once; a report never appearing is the measurement
         * that the screen graph is never populated at all, not merely empty here. */
        static int wl = -1;
        static int armed;
        if (wl < 0) {
            const char *e = getenv("P2_WATCH_LIST");
            wl = e && *e && *e != '0';
        }
        if (wl && !armed && table) {
            p2_watch_write_obj((uintptr_t)table, 0x20);
            armed = 1;
        }
    }
    snprintf(line, sizeof(line),
             "[chooser] list @table+%u*0x20: begin=0x%llx end=0x%llx cap=0x%llx\n",
             cur, (unsigned long long)chs_qword(table + (uint64_t)cur * 0x20 + 8),
             (unsigned long long)chs_qword(table + (uint64_t)cur * 0x20 + 0x10),
             (unsigned long long)chs_qword(table + (uint64_t)cur * 0x20 + 0x18));
    write_str(line);
    /* Every screen's list, not only the current one: an empty list at the current index is the
     * measurement that no transition was registered, and the other rows say whether the table
     * holds any list at all (2026-12-11 (em)). */
    if (p2_hle_guest_pointer(table, 0x20 * 8)) {
        char row[200];
        size_t used = (size_t)snprintf(row, sizeof(row), "[chooser] table rows:");
        for (unsigned i = 0; i < 8u && used + 40u < sizeof(row); i++) {
            const uint64_t b = chs_qword(table + (uint64_t)i * 0x20 + 8);
            const uint64_t e = chs_qword(table + (uint64_t)i * 0x20 + 0x10);
            used += (size_t)snprintf(row + used, sizeof(row) - used, " [%u]%llx..%llx", i,
                                     (unsigned long long)b, (unsigned long long)e);
        }
        snprintf(row + used, sizeof(row) - used, "\n");
        write_str(row);
    }
    /* The screen record the router selects: `0x4080730a lea (%rax,%rcx,1),%r12` with
     * `rax = [router+0x10]` and `rcx = current*0x90`, then `0x4080730f mov 0x8(%r12),%rax` and
     * `0x40807314 mov 0x18(%r12),%rdi`. Printing its flags, show callback and object says whether
     * the selected screen is alive at all (2026-12-11 (eo)). */
    {
        const uint64_t screens = chs_qword(router + 0x10);
        const uint64_t rec = screens ? screens + (uint64_t)cur * 0x90 : 0;
        if (rec && p2_hle_guest_pointer(rec, 0x90)) {
            snprintf(line, sizeof(line),
                     "[chooser] screen[%u] rec=0x%llx g8=0x%llx g18=0x%llx show28=0x%llx "
                     "obj30=0x%llx g38=0x%llx g40=0x%llx g48=0x%llx hide58=0x%llx ctl88=0x%llx\n",
                     cur, (unsigned long long)rec, (unsigned long long)chs_qword(rec + 0x8),
                     (unsigned long long)chs_qword(rec + 0x18),
                     (unsigned long long)chs_qword(rec + 0x28),
                     (unsigned long long)chs_qword(rec + 0x30),
                     (unsigned long long)chs_qword(rec + 0x38),
                     (unsigned long long)chs_qword(rec + 0x40),
                     /* `0x40807308`/`0x40807310` test `+0x48` and `+0x38` before the hide
                      * `0x4080731d call *0x58(rec)`; `0x403002a0` (screen 1's tick) dispatches
                      * through `[rec+0x88]->vt[0x18]` (2026-12-11 (eo)). */
                     (unsigned long long)chs_qword(rec + 0x48),
                     (unsigned long long)chs_qword(rec + 0x58),
                     (unsigned long long)chs_qword(rec + 0x88));
            write_str(line);
        }
    }
    if (!begin || end <= begin || !p2_hle_guest_pointer(begin, 0x68))
        return;
    unsigned count = (unsigned)((end - begin) / 0x68);
    if (count > 32)
        count = 32;
    for (unsigned i = 0; i < count; i++) {
        uint64_t a = begin + (uint64_t)i * 0x68;
        if (!p2_hle_guest_pointer(a, 0x68))
            break;
        uint64_t obj = a + 0x8;
        snprintf(line, sizeof(line),
                 "[chooser] %u entry=0x%llx obj=0x%llx vt=0x%llx g10=0x%llx g18=0x%llx "
                 "g20=0x%llx pred30=0x%llx g40=0x%llx g50=0x%llx pred60=0x%llx\n",
                 i, (unsigned long long)a, (unsigned long long)obj,
                 (unsigned long long)chs_qword(obj), (unsigned long long)chs_qword(a + 0x10),
                 (unsigned long long)chs_qword(a + 0x18), (unsigned long long)chs_qword(a + 0x20),
                 (unsigned long long)chs_qword(a + 0x30), (unsigned long long)chs_qword(a + 0x40),
                 (unsigned long long)chs_qword(a + 0x50), (unsigned long long)chs_qword(a + 0x60));
        write_str(line);
    }
}

static int p2_chooser_handle(ucontext_t *uc, unsigned long long rip)
{
    /* Re-arm after the single-step the previous sample asked for: the byte at the site is
     * back to its original value, the one instruction has run, so putting the INT3 back
     * here catches the next chooser call without ever trapping twice on the same
     * instruction. TF is cleared before the guest resumes. */
    if (g_chs_step) {
        g_chs_step = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
        if (g_chs_host && g_chs_dumps < P2_CHOOSER_DUMPS)
            *(volatile unsigned char *)g_chs_host = 0xcc;
        else
            g_chs_host = 0;
        return 1;
    }
    if (!g_chs_host || (uintptr_t)rip != g_chs_host + 1)
        return 0;
    uint64_t guest_fs = fs_get();
    restore_host_fs();
    *(volatile unsigned char *)g_chs_host = g_chs_orig;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)g_chs_host;
    char line[128];
    {
        uint64_t rbp = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
        uint64_t b = chs_qword(rbp - 0x48), e2 = chs_qword(rbp - 0x40);
        /* Print only when the state the walk sees changes: the screen, its table and the current
         * list. A per-frame cap of 40 samples never reached the moment after the load, so a switch
         * could not be reported at all (2026-12-11 (en)). */
        static uint64_t sig_prev;
        static unsigned sig_printed;
        const uint64_t router = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R15];
        const uint64_t sig = (router ? chs_qword(router + 0x30) : 0) ^ (b << 1) ^ (e2 << 17) ^
                             (router ? chs_qword(router + 0x78) << 41 : 0);
        if (sig == sig_prev && sig_printed)
            goto chooser_done;
        sig_prev = sig;
        sig_printed = 1;
        snprintf(line, sizeof(line), "[chooser] sample %u candidates=%llu\n", g_chs_dumps,
                 (unsigned long long)((b && e2 > b) ? (e2 - b) / 0x68 : 0));
    }
    write_str(line);
    p2_chooser_dump(uc);
chooser_done:
    g_chs_dumps++;
    if (g_chs_dumps >= P2_CHOOSER_DUMPS)
        g_chs_host = 0; /* enough samples: stop perturbing the loop */
    else {
        /* Re-arm after exactly one guest instruction via TF; see the branch above. */
        uc->uc_mcontext.gregs[REG_EFL] |= (greg_t)0x100;
        g_chs_step = 1;
    }
    fs_set(guest_fs);
    return 1;
}

/* ---- gate call-site probe (P2_GATE_SITE=1) --------------------------------------
 * The screen gate `0x402ece70` is evaluated at exactly one place: `0x403000d5 call 0x402ece70`
 * inside the chooser policy `0x403000a0` (mode 0). A 10 Hz host watch cannot see the single
 * frame where `p1` and `p3` hold together, and it reads a module it found by scanning, not the
 * one the gate was called on. This probe arms one INT3 at `0x403000da`, the instruction after
 * the call, so `al` is the gate's own answer and `rbx` is the switch whose `+0x80` is the module
 * the gate was called on. Every field below is read from guest memory at that moment; no guest
 * code is called from the trap, because the guest is mid-call. `p3` is reported as the slot
 * address the gate would call (`[[module+0x30]+8]->vt[0x40]`) and its object, and `p5` as the
 * record `[module+0x28]`; the gate's own `al` is the authoritative combination of all five. */
#define P2_GATE_SITE_GUEST 0x3000daull
static uintptr_t g_gs_host;
static unsigned char g_gs_orig;
static int g_gs_step;
static unsigned g_gs_hits;
#define P2_GATE_SITE_MAX 4000u

static void p2_gate_site_arm(void)
{
    if (!g_image || g_gs_host)
        return;
    const char *e = getenv("P2_GATE_SITE");
    if (!e || !*e || *e == '0')
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)P2_GATE_SITE_GUEST;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (!p2_hle_guest_pointer(host, 1) ||
        mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        char line[192];
        snprintf(line, sizeof(line), "[trace] gate site NOT armed at guest 0x%llx: %s\n",
                 (unsigned long long)P2_GATE_SITE_GUEST, errno ? strerror(errno) : "not guest memory");
        fputs(line, stderr);
        return;
    }
    g_gs_orig = *(volatile unsigned char *)host;
    *(volatile unsigned char *)host = 0xcc;
    g_gs_host = host;
    char line[192];
    snprintf(line, sizeof(line), "[trace] gate site armed at guest 0x%llx (original 0x%02x)\n",
             (unsigned long long)P2_GATE_SITE_GUEST, g_gs_orig);
    fputs(line, stderr);
    fflush(NULL);
}

static int p2_gate_site_handle(ucontext_t *uc, unsigned long long rip)
{
    if (g_gs_step) {
        g_gs_step = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
        if (g_gs_host && g_gs_hits < P2_GATE_SITE_MAX)
            *(volatile unsigned char *)g_gs_host = 0xcc;
        else
            g_gs_host = 0;
        return 1;
    }
    if (!g_gs_host || (uintptr_t)rip != g_gs_host + 1)
        return 0;
    uint64_t guest_fs = fs_get();
    restore_host_fs();
    *(volatile unsigned char *)g_gs_host = g_gs_orig;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)g_gs_host;
    const int gate = (int)(uc->uc_mcontext.gregs[REG_RAX] & 0xff);
    const uint64_t sw = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBX];
    const uint64_t module = chs_qword(sw + 0x80);
    /* `0x40ca8330` is the app global the gate's `p4` reads (`0x402eceb0 mov 0x40ca8330,%rax`),
     * the same address `src/runtime/modules/libgnmdriver.c` uses for its watch. */
    const uint64_t app = chs_qword(0x40ca8330ull);
    const uint64_t o30 = chs_qword(module + 0x30);
    const uint64_t ifc = o30 ? chs_qword(o30 + 8) : 0;
    const uint64_t vt = ifc ? chs_qword(ifc) : 0;
    const uint64_t slot = vt ? chs_qword(vt + 0x40) : 0;
    const uint64_t router = g_chs_router;
    unsigned cur = 0;
    if (router && p2_hle_guest_pointer(router + 0x78, 4))
        memcpy(&cur, (const void *)(uintptr_t)(router + 0x78), sizeof(cur));
    const int p1 = (app && p2_hle_guest_pointer(app + 0x6ee, 1))
                       ? (*(volatile unsigned char *)(uintptr_t)(app + 0x6ee) ? 1 : 0)
                       : -1;
    const int p2 = p2_hle_guest_pointer(module + 0x3c, 1)
                       ? (*(volatile unsigned char *)(uintptr_t)(module + 0x3c) ? 1 : 0)
                       : -1;
    const int p4 = (app && p2_hle_guest_pointer(app + 0xb8e, 1))
                       ? (*(volatile unsigned char *)(uintptr_t)(app + 0xb8e) == 0 ? 1 : 0)
                       : -1;
    /* Change-driven, but a gate result of 1 is always printed: that is the frame the host watch
     * could never catch. */
    static uint64_t sig_prev;
    static unsigned printed;
    const uint64_t sig = (uint64_t)gate ^ ((uint64_t)p1 << 4) ^ ((uint64_t)p2 << 8) ^
                         ((uint64_t)p4 << 12) ^ (module << 20) ^ (o30 << 3) ^ ((uint64_t)cur << 44);
    if ((sig != sig_prev || !printed) && g_gs_hits < P2_GATE_SITE_MAX) {
        sig_prev = sig;
        printed = 1;
        char line[400];
        snprintf(line, sizeof(line),
                 "[gatesite] gate=%d module=0x%llx p1=%d p1_addr=0x%llx p2=%d p3slot=0x%llx "
                 "p3obj=0x%llx p4=%d p5rec=0x%llx 0x3c=%d 0x30=0x%llx 0x28=0x%llx "
                 "router=0x%llx current=%u switch=0x%llx ctl88=0x%llx ctlvt=0x%llx "
                 "vt18=0x%llx\n",
                 gate, (unsigned long long)module, p1,
                 (unsigned long long)(app ? app + 0x6ee : 0), p2, (unsigned long long)slot,
                 (unsigned long long)ifc, p4, (unsigned long long)chs_qword(module + 0x28),
                 p2_hle_guest_pointer(module + 0x3c, 1)
                     ? (int)*(volatile unsigned char *)(uintptr_t)(module + 0x3c)
                     : -1,
                 (unsigned long long)o30, (unsigned long long)chs_qword(module + 0x28),
                 (unsigned long long)router, cur, (unsigned long long)sw,
                 /* `0x403002a0` (screen 1's show, reached from `0x408072e4 call *0x28(rec)` through
                  * the trampoline `0x4080b880`) does `0x403002b2 mov 0x88(%rbx),%rdi; mov (%rdi),%rax;
                  * jmp *0x18(%rax)`: `[switch+0x88]` is the screen's controller and `vt[0x18]` its
                  * update (2026-12-11 (eo)). */
                 (unsigned long long)chs_qword(sw + 0x88),
                 (unsigned long long)chs_qword(chs_qword(sw + 0x88)),
                 (unsigned long long)chs_qword(chs_qword(chs_qword(sw + 0x88)) + 0x18));
        write_str(line);
    }
    g_gs_hits++;
    if (g_gs_hits >= P2_GATE_SITE_MAX)
        g_gs_host = 0;
    else {
        uc->uc_mcontext.gregs[REG_EFL] |= (greg_t)0x100;
        g_gs_step = 1;
    }
    fs_set(guest_fs);
    return 1;
}

/* ---- controller start probe (P2_CTL_SITE=1) -------------------------------------
 * `0x4033e6c0` is `InitStateController`'s start slot (vtable `0x40c37300` slot `0x18`):
 * `0x4033e6c9 cmpq $0x0,0x10(%rbx); je 0x4033e6e3` — with `[ctl+0x10] == 0` it returns without
 * calling `vt[0x58]` (begin) and without setting `[ctl+0x18] = 1`. This probe traps at its entry
 * and prints the controller's own fields, so a null target is measured, not inferred
 * (2026-12-11 (ep)). */
#define P2_CTL_SITE_GUEST 0x33e6c0ull
static uintptr_t g_cs_host;
static unsigned char g_cs_orig;
static int g_cs_step;
static unsigned g_cs_hits;
#define P2_CTL_SITE_MAX 200u

static void p2_ctl_site_arm(void)
{
    if (!g_image || g_cs_host)
        return;
    const char *e = getenv("P2_CTL_SITE");
    if (!e || !*e || *e == '0')
        return;
    uintptr_t host = (uintptr_t)g_image->base + (uintptr_t)P2_CTL_SITE_GUEST;
    uintptr_t page = host & ~(uintptr_t)0xfff;
    if (!p2_hle_guest_pointer(host, 1) ||
        mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        char line[192];
        snprintf(line, sizeof(line), "[trace] ctl site NOT armed at guest 0x%llx: %s\n",
                 (unsigned long long)P2_CTL_SITE_GUEST, errno ? strerror(errno) : "not guest memory");
        fputs(line, stderr);
        return;
    }
    g_cs_orig = *(volatile unsigned char *)host;
    *(volatile unsigned char *)host = 0xcc;
    g_cs_host = host;
    char line[192];
    snprintf(line, sizeof(line), "[trace] ctl site armed at guest 0x%llx (original 0x%02x)\n",
             (unsigned long long)P2_CTL_SITE_GUEST, g_cs_orig);
    fputs(line, stderr);
    fflush(NULL);
}

static int p2_ctl_site_handle(ucontext_t *uc, unsigned long long rip)
{
    if (g_cs_step) {
        g_cs_step = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
        if (g_cs_host && g_cs_hits < P2_CTL_SITE_MAX)
            *(volatile unsigned char *)g_cs_host = 0xcc;
        else
            g_cs_host = 0;
        return 1;
    }
    if (!g_cs_host || (uintptr_t)rip != g_cs_host + 1)
        return 0;
    uint64_t guest_fs = fs_get();
    restore_host_fs();
    *(volatile unsigned char *)g_cs_host = g_cs_orig;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)g_cs_host;
    const uint64_t ctl = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
    const uint64_t vt = chs_qword(ctl);
    char line[320];
    snprintf(line, sizeof(line),
             "[ctlsite] hit=%u ctl=0x%llx vt=0x%llx g10=0x%llx g18=%d begin58=0x%llx "
             "g20=0x%llx g28=0x%llx g30=0x%llx ret=0x%llx\n",
             g_cs_hits, (unsigned long long)ctl, (unsigned long long)vt,
             (unsigned long long)chs_qword(ctl + 0x10),
             p2_hle_guest_pointer(ctl + 0x18, 1)
                 ? (int)*(volatile unsigned char *)(uintptr_t)(ctl + 0x18)
                 : -1,
             (unsigned long long)(vt ? chs_qword(vt + 0x58) : 0),
             (unsigned long long)chs_qword(ctl + 0x20),
             (unsigned long long)chs_qword(ctl + 0x28),
             (unsigned long long)chs_qword(ctl + 0x30),
             (unsigned long long)chs_qword((uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RSP]));
    write_str(line);
    g_cs_hits++;
    if (g_cs_hits >= P2_CTL_SITE_MAX)
        g_cs_host = 0;
    else {
        uc->uc_mcontext.gregs[REG_EFL] |= (greg_t)0x100;
        g_cs_step = 1;
    }
    fs_set(guest_fs);
    return 1;
}

static void p2_break_arm(void)
{
    if (!g_image)
        return;
    p2_chooser_arm();
    p2_gate_site_arm();
    p2_ctl_site_arm();
    const char *e = getenv("P2_BREAK_GUEST");
    if (!e || !*e) {
        g_brk_armed = g_chs_host != 0 || g_gs_host != 0 || g_cs_host != 0;
        fflush(NULL);
        return;
    }
    g_brk_hit_cap = p2_break_hit_cap(getenv("P2_BREAK_HIT_CAP"));
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", e);
    char *p = buf;
    for (int i = 0; i < P2_BREAK_MAX && p && *p; i++) {
        char *end = NULL;
        unsigned long long guest = strtoull(p, &end, 16);
        char line[224];
        if (!guest)
            break;
        /* Two address forms are accepted. Everything docs/BOOTLOG.md prints is the
         * biased host address (`0x403520e0`, i.e. P2_GUEST_BIAS + the offset), while
         * the probes' own traces speak in image offsets (`0x3520e0`). An address that
         * lands inside the biased image is converted once here instead of failing as
         * "not guest memory" with a stale errno (2026-12-08: every arm in the 0x4030xxxx
         * form was refused that way, which read like a guest condition). */
        const uintptr_t image_base = (uintptr_t)g_image->base;
        if (guest >= image_base && guest < image_base + g_image->span)
            guest -= image_base;
        uintptr_t host = image_base + (uintptr_t)guest;
        uintptr_t page = host & ~(uintptr_t)0xfff;
        errno = 0;
        if (guest >= g_image->span) {
            snprintf(line, sizeof(line),
                     "[trace] break NOT armed at 0x%llx: outside the image span 0x%llx\n",
                     guest, (unsigned long long)g_image->span);
            fputs(line, stderr);
        } else if (mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            snprintf(line, sizeof(line), "[trace] break NOT armed at guest 0x%llx: %s\n",
                     guest, strerror(errno));
            fputs(line, stderr);
        } else {
            g_brk[i].host = host;
            g_brk[i].orig = *(volatile unsigned char *)host;
            g_brk[i].hits = 0;
            g_brk[i].stepping = 0;
            *(volatile unsigned char *)host = 0xcc;
            snprintf(line, sizeof(line),
                     "[trace] break armed at guest 0x%llx (original byte 0x%02x, hit cap %u)\n",
                     guest, g_brk[i].orig, g_brk_hit_cap);
            fputs(line, stderr);
        }
        p = (end && (*end == ',' || *end == ';')) ? end + 1 : NULL;
    }
    g_brk_armed = 1;
    fflush(NULL);
}

/* P2_DUMP_TABLES=0x40c2fd70:16,0x40c2fe30:48
 *
 * Some tables the guest dispatches through are not in the file image: the page around
 * 0x40c2fd60 (a class vtable family) is zero on disk and holds live code pointers only
 * after the guest's own static initialisation. Reading a slot target out of a live run
 * is therefore the only way to name the function a virtual call lands in, so this
 * prints the tables verbatim at the end of the run. Values that are neither zero nor in
 * the biased image range are printed too: an unfilled slot and a pointer into host
 * memory mean different things. */
static void p2_dump_tables(void)
{
    const char *e = getenv("P2_DUMP_TABLES");
    if (!e || !*e)
        return;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", e);
    for (char *p = buf; p && *p;) {
        char *end = NULL;
        unsigned long long at = strtoull(p, &end, 16);
        if (!at || !end)
            break;
        unsigned long n = 8;
        if (*end == ':') {
            n = strtoul(end + 1, &end, 10);
            if (n == 0 || n > 96)
                n = 8;
        }
        char line[160];
        snprintf(line, sizeof(line), "[dump] table 0x%llx (%lu qwords):", at, n);
        write_str(line);
        unsigned shown = 0;
        for (unsigned long k = 0; k < n; k++) {
            uint64_t v = 0;
            if (!p2_hle_guest_pointer((uint64_t)(at + k * 8), 8))
                break;
            memcpy(&v, (const void *)(uintptr_t)(at + k * 8), sizeof(v));
            char item[40];
            snprintf(item, sizeof(item), " %03lx=0x%llx", k * 8, (unsigned long long)v);
            write_str(item);
            shown++;
        }
        write_str(shown ? "\n" : " (not mapped)\n");
        p = (end && (*end == ',' || *end == ';')) ? end + 1 : NULL;
    }
}

static int p2_read_qword(uint64_t addr, uint64_t *out)
{
    if (!addr || (addr & 7) || !p2_hle_guest_pointer(addr, 8))
        return 0;
    memcpy(out, (const void *)(uintptr_t)addr, sizeof(*out));
    return 1;
}

/* A float field is naturally 4-byte aligned: reading it through p2_read_qword at an
 * address like timer+0xc fails the qword alignment check and leaves the caller's zero,
 * which reads as a measured 0.0. This is the reader for fields the image aligns to 4. */
static int p2_read_u32(uint64_t addr, uint32_t *out)
{
    if (!addr || (addr & 3) || !p2_hle_guest_pointer(addr, 4))
        return 0;
    memcpy(out, (const void *)(uintptr_t)addr, sizeof(*out));
    return 1;
}

/* The widget's own resource map is an MSVC `std::map`: the header's sentinel node is at
 * map+0x18, the sentinel's parent at +0x8 is the root, and a node has its left child at
 * +0x0, its parent at +0x8, its right child at +0x10, its `_Isnil` byte at +0x19, the
 * `uint32_t` key at +0x20 and the mapped value at +0x28. The readiness slot `0x402bc200`
 * answers ready only when the map is null, or neither key (widget+0x54, widget+0x58) is
 * present and widget+0x5c is zero (`0x402be7f0`). This find mirrors that walk, so a stalled
 * state 4 names the term that is false instead of the map pointer that is not.
 * Returns 1 when `key` is present, and writes the node address to `*node_out`. */
static int p2_map_find_u32(uint64_t map, uint32_t key, uint64_t *node_out)
{
    uint64_t sentinel = 0, node = 0;
    *node_out = 0;
    if (!map || !p2_read_qword(map + 0x18, &sentinel) || !sentinel)
        return 0;
    if (!p2_read_qword(sentinel + 0x8, &node))
        return 0;
    for (int depth = 0; depth < 512 && node && node != sentinel; depth++) {
        uint32_t nkey = 0;
        if (!p2_hle_guest_pointer(node + 0x19, 1))
            return 0;
        if (*(const unsigned char *)(uintptr_t)(node + 0x19))
            return 0;
        if (!p2_read_u32(node + 0x20, &nkey))
            return 0;
        if (nkey == key) {
            *node_out = node;
            return 1;
        }
        if (!p2_read_qword(node + (nkey < key ? 0x10 : 0x0), &node))
            return 0;
    }
    return 0;
}

/* P2_SCAN_VT=0x40c2fe30,0x40c2fd70
 *
 * Live instances of a class vtable. The guest allocates through the runtime's malloc, so
 * an object sits in host heap memory and its address changes on every run; a trace that
 * names "the object with vtable X" is therefore not reproducible until the instance is
 * found by scanning for the vtable word instead of by address. The fields printed are the
 * ones the front-end path turns on: the child at +0x180, the listener container at
 * +0x1a0, and for a child object its own vtable and +0x19 flag. */
static void p2_scan_vtables(void)
{
    const char *e = getenv("P2_SCAN_VT");
    if (!e || !*e)
        return;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", e);
    uint64_t wanted[8];
    int nwanted = 0;
    for (char *p = buf; p && *p && nwanted < 8;) {
        char *end = NULL;
        uint64_t v = strtoull(p, &end, 16);
        if (!v)
            break;
        wanted[nwanted++] = v;
        p = (end && (*end == ',' || *end == ';')) ? end + 1 : NULL;
    }
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) {
        write_str("[scan] /proc/self/maps unavailable\n");
        return;
    }
    char line[512];
    uint64_t scanned = 0;
    while (fgets(line, sizeof(line), m)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[0] != 'r' || perms[1] != 'w')
            continue;
        if (hi <= lo || hi - lo > (1ull << 30))
            continue; /* a GPU window or a direct-memory pool, not the allocator's heap */
        for (uint64_t page = lo; page < hi; page += 0x1000) {
            unsigned char vec = 0;
            if (mincore((void *)(uintptr_t)page, 0x1000, &vec) != 0 || !(vec & 1))
                continue;
            uint64_t stop = page + 0x1000;
            if (stop > hi)
                stop = hi;
            for (uint64_t at = page; at + 8 <= stop; at += 8) {
                uint64_t v = *(const uint64_t *)(uintptr_t)at;
                for (int w = 0; w < nwanted; w++) {
                    if (v != wanted[w])
                        continue;
                    char out[512];
                    uint64_t child = 0, f178 = 0, f188 = 0, f1a0 = 0, f1a8 = 0, f1b0 = 0, f1b8 = 0;
                    p2_read_qword(at + 0x178, &f178);
                    p2_read_qword(at + 0x180, &child);
                    p2_read_qword(at + 0x188, &f188);
                    p2_read_qword(at + 0x1a0, &f1a0);
                    p2_read_qword(at + 0x1a8, &f1a8);
                    p2_read_qword(at + 0x1b0, &f1b0);
                    p2_read_qword(at + 0x1b8, &f1b8);
                    uint64_t cvt = 0, c178 = 0, c1a0 = 0;
                    int c19 = -1;
                    if (child && p2_read_qword(child, &cvt)) {
                        p2_read_qword(child + 0x178, &c178);
                        p2_read_qword(child + 0x1a0, &c1a0);
                        unsigned char b = 0;
                        if (p2_hle_guest_pointer(child + 0x19, 1)) {
                            b = *(const unsigned char *)(uintptr_t)(child + 0x19);
                            c19 = b;
                        }
                    }
                    snprintf(out, sizeof(out),
                             "[scan] vt 0x%llx at 0x%llx: +178=0x%llx +180=0x%llx +188=0x%llx "
                             "+1a0=0x%llx +1a8=0x%llx +1b0=0x%llx +1b8=0x%llx | child vt=0x%llx "
                             "+178=0x%llx +1a0=0x%llx b19=%d\n",
                             (unsigned long long)wanted[w], (unsigned long long)at,
                             (unsigned long long)f178, (unsigned long long)child,
                             (unsigned long long)f188, (unsigned long long)f1a0,
                             (unsigned long long)f1a8, (unsigned long long)f1b0,
                             (unsigned long long)f1b8, (unsigned long long)cvt,
                             (unsigned long long)c178, (unsigned long long)c1a0, c19);
                    write_str(out);
                    /* P2_SCAN_FIELDS=0x18,0x1c,... prints these byte offsets of every hit, so a
                     * class whose interesting bytes are not the notifier's +0x178 block (the
                     * controller's phase and pending-task slot, for instance) can be read from
                     * the same scan without a second run. Read-only. */
                    const char *fs = getenv("P2_SCAN_FIELDS");
                    if (fs && *fs) {
                        char fbuf[192];
                        snprintf(fbuf, sizeof(fbuf), "%s", fs);
                        char fout[480];
                        int used = snprintf(fout, sizeof(fout), "[scan]   fields of 0x%llx:",
                                            (unsigned long long)at);
                        for (char *fp = fbuf; fp && *fp && used < (int)sizeof(fout) - 40;) {
                            char *fend = NULL;
                            unsigned long off = strtoul(fp, &fend, 16);
                            if (!fend)
                                break;
                            uint64_t v = 0;
                            if (p2_read_qword(at + off, &v))
                                used += snprintf(fout + used, sizeof(fout) - (size_t)used,
                                                 " +%lx=0x%llx", off, (unsigned long long)v);
                            fp = (fend && (*fend == ',' || *fend == ';')) ? fend + 1 : NULL;
                        }
                        used += snprintf(fout + used, sizeof(fout) - (size_t)used, "\n");
                        write_str(fout);
                    }
                }
            }
            scanned += 0x1000;
        }
    }
    fclose(m);
    char tail[128];
    snprintf(tail, sizeof(tail), "[scan] %llu KiB of anonymous writable memory examined\n",
             (unsigned long long)(scanned >> 10));
    write_str(tail);
}

/* P2_PEEK=p<addr>+<off>:<n>[,<addr>:<n>]
 *
 * Prints guest memory at the end of the run. `p` means "read the pointer stored at this address
 * and print n qwords there"; `+<off>` adds a byte offset to that pointer. Read-only, and the
 * pointer is re-checked with p2_hle_guest_pointer, so a stale address prints nothing instead of
 * faulting the harness. This exists because the front end keeps its scheduler and task holders in
 * heap objects whose addresses change every run: naming a class from `[app+0x50]` needs the live
 * pointer, not a fixed address. */
static void p2_peek(void)
{
    const char *e = getenv("P2_PEEK");
    if (!e || !*e)
        return;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", e);
    for (char *p = buf; p && *p;) {
        int indirect = 0;
        uint64_t add = 0;
        if (*p == 'p' || *p == 'P') {
            indirect = 1;
            p++;
        }
        char *end = NULL;
        unsigned long long base = strtoull(p, &end, 16);
        if (!base || !end)
            break;
        if (*end == '+') {
            add = strtoull(end + 1, &end, 16);
        }
        unsigned long n = 8;
        if (*end == ':') {
            n = strtoul(end + 1, &end, 10);
            if (n == 0 || n > 64)
                n = 8;
        }
        uint64_t at = base;
        if (indirect) {
            uint64_t v = 0;
            if (!p2_read_qword(base, &v) || !v) {
                write_str("[peek] pointer not readable or null\n");
                p = (end && (*end == ',' || *end == ';')) ? end + 1 : NULL;
                continue;
            }
            at = v;
        }
        at += add;
        char line[96];
        snprintf(line, sizeof(line), "[peek] 0x%llx (%lu qwords):", (unsigned long long)at, n);
        write_str(line);
        unsigned shown = 0;
        for (unsigned long k = 0; k < n; k++) {
            uint64_t v = 0;
            if (!p2_read_qword(at + k * 8, &v))
                break;
            char item[40];
            snprintf(item, sizeof(item), " %03lx=0x%llx", k * 8, (unsigned long long)v);
            write_str(item);
            shown++;
        }
        write_str(shown ? "\n" : " (not mapped)\n");
        p = (end && (*end == ',' || *end == ';')) ? end + 1 : NULL;
    }
}

static int p2_break_handle(int sig, ucontext_t *uc, unsigned long long rip)
{
    if (sig != SIGTRAP || !g_brk_armed)
        return 0;
    if (p2_chooser_handle(uc, rip))
        return 1;
    if (p2_gate_site_handle(uc, rip))
        return 1;
    if (p2_ctl_site_handle(uc, rip))
        return 1;
    /* A repeatable INT3 cannot be re-inserted before the original instruction runs: the guest would
     * immediately trap the same address again. The hit restores the byte and sets TF; this is the
     * SIGTRAP after that one instruction, so re-arm only now and clear TF before resuming. */
    const long trap_tid = (long)syscall(SYS_gettid);
    for (int i = 0; i < P2_BREAK_MAX; i++) {
        if (!g_brk[i].stepping || g_brk[i].step_tid != trap_tid)
            continue;
        g_brk[i].stepping = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
        if (g_brk[i].host && g_brk[i].hits < g_brk_hit_cap)
            *(volatile unsigned char *)g_brk[i].host = 0xcc;
        else
            g_brk[i].host = 0;
        return 1;
    }
    for (int i = 0; i < P2_BREAK_MAX; i++) {
        if (!g_brk[i].host || (uintptr_t)rip != g_brk[i].host + 1)
            continue;
        uint64_t guest_fs = fs_get();
        restore_host_fs();
        *(volatile unsigned char *)g_brk[i].host = g_brk[i].orig;
        uint64_t caller = 0;
        uint64_t sp = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
        if (p2_hle_guest_pointer(sp, 8))
            memcpy(&caller, (const void *)(uintptr_t)sp, sizeof(caller));
        /* A message handler's first move is to read msg+8 (the type) and msg+0x10
         * (the already-handled flag); the object's +0x68 is the service both the switch
         * and the controller look up, so logging them at the hit identifies which
         * message reached which receiver without adding another probe pass. */
        uint64_t rdi = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
        uint64_t rsi = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RSI];
        unsigned msg_type = 0;
        uint64_t msg10 = 0, msg18 = 0, rdi68 = 0;
        if (p2_hle_guest_pointer(rsi + 8, 4))
            memcpy(&msg_type, (const void *)(uintptr_t)(rsi + 8), sizeof(msg_type));
        if (p2_hle_guest_pointer(rsi + 0x18, 8)) {
            memcpy(&msg10, (const void *)(uintptr_t)(rsi + 0x10), sizeof(msg10));
            memcpy(&msg18, (const void *)(uintptr_t)(rsi + 0x18), sizeof(msg18));
        }
        if (p2_hle_guest_pointer(rdi + 0x68, 8))
            memcpy(&rdi68, (const void *)(uintptr_t)(rdi + 0x68), sizeof(rdi68));
        /* The screen-notification producers dispatch to `[this+0x180]` and return early
         * when that target's byte +0x19 is non-zero, so both are logged at every hit. */
        uint64_t rdv = 0;
        if (rdi && p2_hle_guest_pointer(rdi, 8))
            memcpy(&rdv, (const void *)(uintptr_t)rdi, sizeof(rdv));
        /* The controller's pending-task slot (+0x40) and phase bytes (+0x18/+0x1c) decide whether the
         * front-end task is still referenced when its message entry runs, so they are logged at the
         * same hit as the object itself. */
        uint64_t rdi18 = 0, rdi1c = 0, rdi40 = 0, rdi20 = 0, rdi60 = 0, rdi88 = 0;
        p2_read_qword(rdi + 0x60, &rdi60);
        if (p2_hle_guest_pointer(rdi + 0x88, 1))
            rdi88 = *(const unsigned char *)(uintptr_t)(rdi + 0x88);
        p2_read_qword(rdi + 0x18, &rdi18);
        p2_read_qword(rdi + 0x1c, &rdi1c);
        p2_read_qword(rdi + 0x20, &rdi20);
        p2_read_qword(rdi + 0x40, &rdi40);
        /* The controller's update takes its internal state from a selected list node's
         * `+0x20` (`mov 0x20(%rbx),%ebx`), so a hit there is only useful with the node's class
         * and that dword. `rbx` is not otherwise printed with its vtable, and the node is a heap
         * object, which `p2_hle_guest_pointer` accepts. Read-only. */
        uint64_t rbx_ = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBX];
        uint64_t rbxvt = 0;
        unsigned rbx20 = 0;
        int rbx20ok = 0;
        if (rbx_ > 0x10000 && p2_hle_guest_pointer(rbx_, 8))
            memcpy(&rbxvt, (const void *)(uintptr_t)rbx_, sizeof(rbxvt));
        if (rbx_ > 0x10000 && p2_hle_guest_pointer(rbx_ + 0x24, 4)) {
            memcpy(&rbx20, (const void *)(uintptr_t)(rbx_ + 0x20), sizeof(rbx20));
            rbx20ok = 1;
        }
        /* The aim controller keeps the two stick axes at +0x160/+0x164, the aim
         * angle at +0x170 and the active byte at +0x48; the game object keeps the
         * aim direction vector at +0x448/+0x44c. Logging them at a hit shows
         * whether an axis reached the aim update and whether the angle moved. */
        float rbx160 = 0.0f, rbx164 = 0.0f, rbx168 = 0.0f, rbx16c = 0.0f, rbx170 = 0.0f;
        int rbx48 = -1;
        if (rbx_ > 0x10000 && p2_hle_guest_pointer(rbx_ + 0x174, 4)) {
            memcpy(&rbx160, (const void *)(uintptr_t)(rbx_ + 0x160), 4);
            memcpy(&rbx164, (const void *)(uintptr_t)(rbx_ + 0x164), 4);
            memcpy(&rbx168, (const void *)(uintptr_t)(rbx_ + 0x168), 4);
            memcpy(&rbx16c, (const void *)(uintptr_t)(rbx_ + 0x16c), 4);
            memcpy(&rbx170, (const void *)(uintptr_t)(rbx_ + 0x170), 4);
            rbx48 = *(const unsigned char *)(uintptr_t)(rbx_ + 0x48);
        }
        float rdi448 = 0.0f, rdi44c = 0.0f;
        if (rdi && p2_hle_guest_pointer(rdi + 0x450, 4)) {
            memcpy(&rdi448, (const void *)(uintptr_t)(rdi + 0x448), 4);
            memcpy(&rdi44c, (const void *)(uintptr_t)(rdi + 0x44c), 4);
        }
        /* Widget visibility is the byte at `+0x84`: the widget manager's hit test
         * (`0x405d5b7c`) and its draw walk both test it, while the update walk does
         * not. Logging it at a hit tells "not drawn" apart from "wrong vtable". */
        int rdi_b84 = -1;
        if (rdi && p2_hle_guest_pointer(rdi + 0x84, 1))
            rdi_b84 = *(const unsigned char *)(uintptr_t)(rdi + 0x84);
        /* The Widget subobject can sit at +8 of the object the vtable names
         * (MainWidget: `rbx = rdi + 8` at 0x405d5ea6), so `SetVisible`'s store to
         * `+0x84` lands at `+0x8c` of `rdi` there. Both bytes are logged. */
        int rdi_b8c = -1;
        if (rdi && p2_hle_guest_pointer(rdi + 0x8c, 1))
            rdi_b8c = *(const unsigned char *)(uintptr_t)(rdi + 0x8c);
        uint64_t rdi180 = 0;
        int rdi_b19 = -1;
        if (p2_hle_guest_pointer(rdi + 0x180, 8)) {
            memcpy(&rdi180, (const void *)(uintptr_t)(rdi + 0x180), sizeof(rdi180));
            if (rdi180 && p2_hle_guest_pointer(rdi180 + 0x19, 1))
                rdi_b19 = *(const unsigned char *)(uintptr_t)(rdi180 + 0x19);
        }
        /* The controller's `+0x48` sub-state is written through different registers on
         * different paths (`movl $0x5,0x48(%rdi)` at 0x402f7bd0 but `movl $0x1,0x48(%r13)`
         * at 0x402f7672), so the vtable of r13/r14/r15 names the target object of those
         * stores. Read-only. */
        uint64_t r13 = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R13];
        uint64_t r14 = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R14];
        uint64_t r15 = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R15];
        uint64_t r13vt = 0, r14vt = 0, r15vt = 0;
        if (r13 > 0x10000 && p2_hle_guest_pointer(r13, 8))
            memcpy(&r13vt, (const void *)(uintptr_t)r13, sizeof(r13vt));
        if (r14 > 0x10000 && p2_hle_guest_pointer(r14, 8))
            memcpy(&r14vt, (const void *)(uintptr_t)r14, sizeof(r14vt));
        if (r15 > 0x10000 && p2_hle_guest_pointer(r15, 8))
            memcpy(&r15vt, (const void *)(uintptr_t)r15, sizeof(r15vt));
        char line[1024];
        if (!getenv("P2_BREAK_COMPACT"))
        snprintf(line, sizeof(line),
                 "[trace] break hit guest 0x%llx hit=%u/%u tid %ld rdi=0x%llx rsi=0x%llx rdx=0x%llx "
                 "rcx=0x%llx r8=0x%llx r9=0x%llx rax=0x%llx rbx=0x%llx rsp=0x%llx ret=0x%llx "
                 "msg.type=0x%x msg10=0x%llx msg18=0x%llx rdi68=0x%llx "
                 "rdi.vt=0x%llx rdi180=0x%llx b19=%d rdi18=0x%llx rdi1c=0x%llx rdi20=0x%llx "
                 "rdi40=0x%llx rdi60=0x%llx rdi88=0x%llx rbxvt=0x%llx rbx20=%d(+%d) "
                 "r13=0x%llx r13vt=0x%llx r14=0x%llx r14vt=0x%llx r15=0x%llx r15vt=0x%llx "
                 "rdi84=%d rdi8c=%d rbx48=%d rbx160=%.4f rbx164=%.4f rbx168=%.4f rbx16c=%.4f "
                 "rbx170=%.4f rdi448=%.4f rdi44c=%.4f\n",
                 (unsigned long long)(g_brk[i].host - (uintptr_t)g_image->base),
                 g_brk[i].hits + 1, g_brk_hit_cap, trap_tid,
                  (unsigned long long)rdi, (unsigned long long)rsi,
                 (unsigned long long)uc->uc_mcontext.gregs[REG_RDX],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_RCX],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_R8],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_R9],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_RAX],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_RBX], (unsigned long long)sp,
                 (unsigned long long)caller, msg_type, (unsigned long long)msg10,
                 (unsigned long long)msg18, (unsigned long long)rdi68,
                 (unsigned long long)rdv, (unsigned long long)rdi180, rdi_b19,
                 (unsigned long long)rdi18, (unsigned long long)rdi1c,                  (unsigned long long)rdi20,
                 (unsigned long long)rdi40, (unsigned long long)rdi60, (unsigned long long)rdi88,
                 (unsigned long long)rbxvt, (int)rbx20, rbx20ok, (unsigned long long)r13,
                 (unsigned long long)r13vt, (unsigned long long)r14, (unsigned long long)r14vt,
                 (unsigned long long)r15, (unsigned long long)r15vt, rdi_b84, rdi_b8c,
                 rbx48, (double)rbx160, (double)rbx164, (double)rbx168, (double)rbx16c,
                 (double)rbx170, (double)rdi448, (double)rdi44c);
        if (!getenv("P2_BREAK_COMPACT"))
            write_str(line);
        /* P2_BREAK_AIM=1: at the aim-update entry 0x402dd470, print the gameplay
         * object's aim angle (rdi+0x170, radians) when it changes by more than
         * 0.2 degrees or every 60 hits. Read-only; used by the live controller. */
        if (getenv("P2_BREAK_AIM")) {
            uint64_t off = g_brk[i].host - (uintptr_t)g_image->base;
            if (off == 0x2dd470 && rdi && p2_hle_guest_pointer(rdi + 0x148, 8)) {
                uint64_t aim_obj = 0;
                memcpy(&aim_obj, (const void *)(uintptr_t)(rdi + 0x148), 8);
                if (aim_obj && p2_hle_guest_pointer(aim_obj + 0x450, 4)) {
                    float ax = 0.0f, ay = 0.0f;
                    memcpy(&ax, (const void *)(uintptr_t)(aim_obj + 0x448), 4);
                    memcpy(&ay, (const void *)(uintptr_t)(aim_obj + 0x44c), 4);
                    float ang = atan2f(ax, ay) * 57.2957795f;
                    static float last_ang = 9999.0f;
                    static unsigned aim_hits = 0;
                    aim_hits++;
                    float diff = ang - last_ang;
                    if (diff < 0.0f) diff = -diff;
                    if (aim_hits <= 5 || diff > 0.2f || aim_hits % 60 == 0) {
                        char al[128];
                        snprintf(al, sizeof(al), "[aim] deg=%.2f x=%.4f y=%.4f hit=%u\n",
                                 (double)ang, (double)ax, (double)ay, aim_hits);
                        write_str(al);
                        last_ang = ang;
                    }
                }
            }
        }
        /* P2_BREAK_STACK=<n>: scan n qwords above rsp for return addresses inside the
         * image and print them, so the caller chain above a one-shot breakpoint is read
         * from the stack instead of guessed. A frame-pointer walk is not used because a
         * leaf function need not have one; the raw scan also catches the return address
         * the fan-out loop pushed. Read-only: nothing is written to guest memory. */
        {
            const char *sn = getenv("P2_BREAK_STACK");
            unsigned long want = sn ? strtoul(sn, NULL, 10) : 0ul;
            if (want) {
                if (want > 256ul)
                    want = 256ul;
                uint64_t base = (uint64_t)(uintptr_t)g_image->base;
                /* The frame chain first: [rbp] is the saved rbp and [rbp+8] the return
                 * address, so the chain names the exact call site above the fan-out.
                 * Functions here are built with frame pointers (the leaf ones are not, so a
                 * raw stack scan follows as a second list). */
                uint64_t rbp = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
                unsigned shown = 0;
                for (unsigned d = 0; d < 10; d++) {
                    uint64_t ret = 0, next = 0;
                    /* p2_read_qword, not p2_hle_guest_pointer: the guest stack is
                     * outside the image, and the pointer check only accepts the
                     * image, direct memory and the arena. */
                    if (!p2_read_qword(rbp + 8, &ret) || !p2_read_qword(rbp, &next))
                        break;
                    if (ret > base && ret < base + 0x1000000ull) {
                        char bt[96];
                        snprintf(bt, sizeof(bt), "[bt] chain %u: guest 0x%llx rbp=0x%llx\n", shown,
                                 (unsigned long long)(ret - base), (unsigned long long)rbp);
                        write_str(bt);
                        shown++;
                    }
                    if (next <= rbp || next - rbp > 0x100000ull)
                        break;
                    rbp = next;
                }
                /* Raw words next: a value the filter above drops (a saved argument, a
                 * pointer into the arena) is what identifies the frame, so the first words
                 * are also printed verbatim with their stack offset. */
                {
                    char raw[320];
                    size_t off = 0;
                    off += (size_t)snprintf(raw + off, sizeof(raw) - off, "[stk]");
                    for (unsigned long k = 0; k < 12 && off + 24 < sizeof(raw); k++) {
                        uint64_t v = 0;
                        if (!p2_read_qword(sp + 8 * k, &v))
                            break;
                        off += (size_t)snprintf(raw + off, sizeof(raw) - off, " %02lx=0x%llx",
                                                k * 8, (unsigned long long)v);
                    }
                    snprintf(raw + off, sizeof(raw) - off, "\n");
                    write_str(raw);
                }
                /* P2_BREAK_HOST=1: the same words, resolved through dladdr, name the
                 * runtime function that called the guest callback. A guest frame whose
                 * saved rbp is a host pointer means the callback was entered from HLE
                 * code, and the host caller is what identifies which import did it. */
                if (getenv("P2_BREAK_HOST")) {
                    for (unsigned long k = 0; k < 40; k++) {
                        uint64_t v = 0;
                        if (!p2_read_qword(sp + 8 * k, &v) || !v)
                            continue;
                        Dl_info di;
                        if (!dladdr((const void *)(uintptr_t)v, &di) || !di.dli_sname)
                            continue;
                        char hl[192];
                        snprintf(hl, sizeof(hl), "[host] %02lx 0x%llx %s+0x%llx\n", k * 8,
                                 (unsigned long long)v, di.dli_sname,
                                 (unsigned long long)(v - (uint64_t)(uintptr_t)di.dli_saddr));
                        write_str(hl);
                    }
                }
                for (unsigned long k = 1; k <= want && shown < 20; k++) {
                    uint64_t v = 0;
                    if (!p2_read_qword(sp + 8 * k, &v))
                        break;
                    if (v <= base || v >= base + 0x1000000ull)
                        continue;
                    char bt[96];
                    snprintf(bt, sizeof(bt), "[bt] frame %u: guest 0x%llx\n", shown,
                             (unsigned long long)(v - base));
                    write_str(bt);
                    shown++;
                }
            }
        }
        /* P2_GATE_WATCH=1: at the state-0 gate site (guest 0x351c0d, rdi = [ctl+0x60]) arm a write watch on
         * exactly that object's +0x88 byte, so the write that would let the controller leave state 0 is
         * captured live with its guest PC. Arming is host instrumentation; the guest memory is not touched. */
        /* P2_PROF_WATCH=1: at the profile-data load `0x403b0f40` (rdi = the OrbisProfileData
         * instance) arm the object watch over `+0xb0..+0xe0`, so the store that fills the
         * `+0xbc` dword the front-end selection gate tests is caught in the same frame. The
         * window is wide on purpose: `+0xb8` is the request state and `+0xbc` the flag, and a
         * single guessed offset would miss a writer that lands beside it. */
        /* P2_WATCH_SCREEN=13: at the profile-completion lambda `0x402f7bd0` (rdi = the
         * object whose `+0x48` sub-state it sets to 5) arm a write watch on that dword, so
         * every writer of the sub-state is named with its guest PC. The lambda is one of
         * them; the report says whether anything else clears it before the update that
         * would act on it runs. */
        if ((g_brk[i].host - (uintptr_t)g_image->base) == 0x2f7bd0 && rdi) {
            const char *ws = getenv("P2_WATCH_SCREEN");
            if (ws && atoi(ws) == 13)
                p2_watch_write_obj((uintptr_t)(rdi + 0x48), 4);
        }
        if (getenv("P2_PROF_WATCH") &&
            (g_brk[i].host - (uintptr_t)g_image->base) == 0x3b0f40 && rdi) {
            p2_watch_write_obj((uintptr_t)(rdi + 0xb0), 0x30);
            write_str("[gate] object watch armed on the profile data +0xb0..+0xe0\n");
        }
        if (getenv("P2_GATE_WATCH") &&
            (g_brk[i].host - (uintptr_t)g_image->base) == 0x351c0d && rdi) {
            p2_watch_write_obj((uintptr_t)(rdi + 0x88), 1);
            write_str("[gate] write watch armed on [ctl+0x60]+0x88 at that live address\n");
        }
        /* P2_SM=1: at the same state-0 gate site, read the whole screen manager that owns the
         * byte (+0x88 ready, +0x80 pending transition, +0x90 current screen, +0x48 timer) and the
         * pending transition's own class, state and timer. 0x402ad535 clears +0x88 whenever
         * +0x80 is non-null, so the pending transition is what keeps the controller in state 0;
         * this line names it. The transition's state machine (FUN_002aeaf0) runs 2 -> 3 -> 4: states
         * 2 and 3 wait on the timer at transition+0x40, which is the *same* object as the manager's
         * +0x48, and state 3's done byte is that timer's +0x8; all are printed. Read-only: nothing
         * is written to guest memory and no guest code is called. The line repeats for as many hits
         * as P2_BREAK_HIT_CAP allows. */
        if (getenv("P2_SM") &&
            (g_brk[i].host - (uintptr_t)g_image->base) == 0x351c0d && rdi) {
            const uint64_t mgr = rdi;
            uint64_t pending = 0, cur = 0, timer = 0, tflag = 0, ptimer = 0;
            uint32_t telapsed = 0, tdurbits = 0;
            uint32_t pstate = 0, ptdone = 0, ptelapsed = 0, ptdurbits = 0;
            uint64_t pvt = 0, ready = 0, pprev = 0, pnext = 0, curvt = 0;
            p2_read_qword(mgr + 0x80, &pending);
            p2_read_qword(mgr + 0x90, &cur);
            p2_read_qword(mgr + 0x48, &timer);
            if (timer) {
                p2_read_qword(timer + 0x8, &tflag);
                p2_read_u32(timer + 0xc, &telapsed);
                p2_read_u32(timer + 0x10, &tdurbits);
            }
            float telapsed_f = 0.0f, tdur_f = 0.0f, ptelapsed_f = 0.0f, ptdur_f = 0.0f;
            memcpy(&telapsed_f, &telapsed, sizeof(telapsed_f));
            memcpy(&tdur_f, &tdurbits, sizeof(tdur_f));
            if (pending) {
                p2_read_qword(pending, &pvt);
                p2_read_qword(pending + 0x28, &pprev);
                p2_read_qword(pending + 0x30, &pnext);
                p2_read_u32(pending + 0x8, &pstate);
                p2_read_qword(pending + 0x40, &ptimer);
                if (ptimer) {
                    p2_read_u32(ptimer + 0x8, &ptdone);
                    p2_read_u32(ptimer + 0xc, &ptelapsed);
                    p2_read_u32(ptimer + 0x10, &ptdurbits);
                }
                memcpy(&ptelapsed_f, &ptelapsed, sizeof(ptelapsed_f));
                memcpy(&ptdur_f, &ptdurbits, sizeof(ptdur_f));
                if (pvt)
                    p2_read_qword(pvt + 0x50, &ready);
            }
            if (cur)
                p2_read_qword(cur, &curvt);
            const uint64_t base = (uint64_t)(uintptr_t)g_image->base;
            unsigned long long pvti = pvt && pvt >= base ? pvt - base : 0;
            unsigned long long rdyi = ready && ready >= base ? ready - base : 0;
            unsigned long long cvti = curvt && curvt >= base ? curvt - base : 0;
            snprintf(line, sizeof(line),
                     "[sm] mgr=0x%llx pending+0x80=0x%llx cur+0x90=0x%llx timer+0x48=0x%llx "
                     "tflag=0x%llx telapsed=0x%x(%.3f) tdur=0x%x(%.3f) | pending state+0x8=%u "
                     "timer+0x40=0x%llx ptdone=%u ptelapsed=0x%x(%.3f) ptdur=0x%x(%.3f) | "
                     "pending vt=0x%llx (img 0x%llx) "
                     "ready[vt+0x50]=0x%llx (img 0x%llx) prev=0x%llx next=0x%llx | cur vt=0x%llx (img 0x%llx)\n",
                     (unsigned long long)mgr, (unsigned long long)pending, (unsigned long long)cur,
                     (unsigned long long)timer, (unsigned long long)tflag,
                     telapsed, (double)telapsed_f, tdurbits, (double)tdur_f,
                     pstate, (unsigned long long)ptimer, ptdone & 0xffu,
                     ptelapsed, (double)ptelapsed_f, ptdurbits, (double)ptdur_f,
                     (unsigned long long)pvt, pvti, (unsigned long long)ready, rdyi,
                     (unsigned long long)pprev, (unsigned long long)pnext,
                     (unsigned long long)curvt, cvti);
            write_str(line);
            /* The pending transition's `next` is the screen it is fading into. In the measured
             * run that is `Sexy::TitleScene` (vtable 0x40c2bde0); its `vt[0x50]` readiness
             * (`0x402bc200`) is `0x402be7f0(+0x10)` AND every request in the loader at `+0x610`
             * done (`0x402cf1c0`). Print both terms and the loader's request objects on their own
             * line, so a state-4 wait is attributed to a term instead of to "the target is not
             * ready". Read-only. */
            if (pnext) {
                uint64_t nvt = 0, namep = 0, ti = 0, wparent = 0, loadb = 0, loade = 0;
                uint64_t rec = 0, next10 = 0, next610 = 0;
                uint32_t nstate = 0, w54 = 0, w8 = 0;
                const uint64_t widget = pnext + 0x10;   /* embedded Widget subobject */
                const uint64_t loader = pnext + 0x610;  /* embedded loader subobject */
                p2_read_qword(pnext, &nvt);
                p2_read_u32(pnext + 0x8, &nstate);
                p2_read_qword(pnext + 0x10, &next10);
                p2_read_qword(pnext + 0x608, &rec);
                p2_read_qword(pnext + 0x610, &next610);
                p2_read_qword(widget + 0x38, &wparent);
                p2_read_u32(widget + 0x54, &w54);
                p2_read_u32(widget + 0x8, &w8);
                p2_read_qword(loader + 0xf8, &loadb);
                p2_read_qword(loader + 0x100, &loade);
                char rtti[48] = "?";
                if (nvt && p2_read_qword(nvt - 8, &ti) && ti &&
                    p2_read_qword(ti + 8, &namep) && namep) {
                    for (int c = 0; c < 47; c++) {
                        unsigned char ch = 0;
                        if (!p2_hle_guest_pointer(namep + (uint64_t)c, 1))
                            break;
                        ch = *(const unsigned char *)(uintptr_t)(namep + (uint64_t)c);
                        rtti[c] = (char)ch;
                        rtti[c + 1] = '\0';
                        if (!ch)
                            break;
                    }
                }
                /* `0x402bc200` (the scene's readiness slot) is
                 * `0x402be7f0(widget + 0x10) && 0x402cf1c0(loader + 0x610)`. The first term
                 * reads the widget's map pointer at `+0x38`, then looks the key at `+0x54` up;
                 * the second walks the loader's request vector. Both are printed, so a stalled
                 * state 4 names the term that has not answered. */
                snprintf(line, sizeof(line),
                         "[title] next=0x%llx vt=0x%llx name=%s state+8=%u "
                         "widget=0x%llx wvt=0x%llx map=0x%llx key=%u w+8=0x%llx "
                         "rec+0x608=0x%llx loader=0x%llx lvt=0x%llx req=0x%llx..0x%llx "
                         "n=%lld\n",
                         (unsigned long long)pnext, (unsigned long long)nvt, rtti, nstate,
                         (unsigned long long)widget, (unsigned long long)next10,
                         (unsigned long long)wparent, w54, (unsigned long long)w8,
                         (unsigned long long)rec, (unsigned long long)loader,
                         (unsigned long long)next610, (unsigned long long)loadb,
                         (unsigned long long)loade,
                         loade >= loadb ? (long long)((loade - loadb) / 0x28) : -1);
                write_str(line);
                /* The widget term of `0x402bc200` is `0x402be7f0(widget + 0x10)`: ready when
                 * the map is null, or neither key (+0x54, +0x58) is present and +0x5c is
                 * zero. Print both keys, +0x5c, each lookup's node and that node's value
                 * byte +0x8, and the verdict, so a stalled state 4 names the false term
                 * instead of the term `map != 0`, which is not the question. Read-only. */
                {
                    uint32_t w58 = 0, w5c = 0, v54b = 0, v58b = 0;
                    uint64_t n54 = 0, n58 = 0, v54 = 0, v58 = 0;
                    int f54, f58, term;
                    p2_read_u32(widget + 0x58, &w58);
                    p2_read_u32(widget + 0x5c, &w5c);
                    f54 = p2_map_find_u32(wparent, w54, &n54);
                    f58 = p2_map_find_u32(wparent, w58, &n58);
                    if (f54) {
                        p2_read_qword(n54 + 0x28, &v54);
                        /* The value is inline at node+0x28; its byte +0x8 is node+0x30 and
                         * that is the byte `0x402be85e` tests (non-zero = done). */
                        if (p2_hle_guest_pointer(n54 + 0x30, 1))
                            v54b = *(const unsigned char *)(uintptr_t)(n54 + 0x30);
                    }
                    if (f58) {
                        p2_read_qword(n58 + 0x28, &v58);
                        if (p2_hle_guest_pointer(n58 + 0x30, 1))
                            v58b = *(const unsigned char *)(uintptr_t)(n58 + 0x30);
                    }
                    /* `0x402be7f0` returns ready when the map is null, or every found
                     * entry's value byte +0x8 is non-zero and widget+0x5c is zero: a found
                     * entry whose byte is zero is a pending job. */
                    term = (wparent == 0) ||
                           ((!f54 || v54b) && (!f58 || v58b) && w5c == 0);
                    snprintf(line, sizeof(line),
                             "[title] ready map=0x%llx k54=%u k58=%u k5c=%u "
                             "found54=%d node=0x%llx val=0x%llx val+8=%u "
                             "found58=%d node=0x%llx val=0x%llx val+8=%u term=%d\n",
                             (unsigned long long)wparent, w54, w58, w5c, f54,
                             (unsigned long long)n54, (unsigned long long)v54, v54b, f58,
                             (unsigned long long)n58, (unsigned long long)v58, v58b, term);
                    write_str(line);
                    /* The pending entry's own bytes, and the map header, so the job the
                     * title waits on is read from that node instead of inferred from the
                     * key. Eight qwords each, at fixed offsets. Read-only. */
                    if (f54) {
                        snprintf(line, sizeof(line),
                                 "[title] node54 0x%llx:", (unsigned long long)n54);
                        write_str(line);
                        for (unsigned k = 0; k < 8; k++) {
                            uint64_t q = 0;
                            p2_read_qword(n54 + (uint64_t)k * 8, &q);
                            snprintf(line, sizeof(line), " %02x=0x%llx",
                                     (unsigned)(k * 8), (unsigned long long)q);
                            write_str(line);
                        }
                        write_str("\n");
                    }
                    if (wparent) {
                        snprintf(line, sizeof(line),
                                 "[title] map 0x%llx:", (unsigned long long)wparent);
                        write_str(line);
                        for (unsigned k = 0; k < 8; k++) {
                            uint64_t q = 0;
                            p2_read_qword(wparent + (uint64_t)k * 8, &q);
                            snprintf(line, sizeof(line), " %02x=0x%llx",
                                     (unsigned)(k * 8), (unsigned long long)q);
                            write_str(line);
                        }
                        write_str("\n");
                    }
                }
                /* Each request slot is 0x28 bytes and holds its object first; the loader's own
                 * check calls `obj->vt[0x10]`. Print up to four objects and that slot, so the
                 * vtable that never answers can be named from the same line. */
                if (loadb && loade > loadb && p2_hle_guest_pointer(loadb, 0x28)) {
                    unsigned n = (unsigned)((loade - loadb) / 0x28);
                    if (n > 4)
                        n = 4;
                    for (unsigned k = 0; k < n; k++) {
                        uint64_t obj = 0, ovt = 0, slot = 0, w18 = 0, wp = 0;
                        uint32_t s14 = 0, s54 = 0, s58 = 0, s5c = 0;
                        p2_read_qword(loadb + (uint64_t)k * 0x28, &obj);
                        if (obj) {
                            p2_read_qword(obj, &ovt);
                            if (p2_hle_guest_pointer(obj + 0x14, 1))
                                s14 = *(const unsigned char *)(uintptr_t)(obj + 0x14);
                            p2_read_qword(obj + 0x18, &w18);
                            p2_read_qword(obj + 0x50, &wp);
                            p2_read_u32(obj + 0x6c, &s54);
                            p2_read_u32(obj + 0x70, &s58);
                            p2_read_u32(obj + 0x74, &s5c);
                            if (ovt)
                                p2_read_qword(ovt + 0x10, &slot);
                        }
                        char rn[40] = "?";
                        if (ovt && p2_read_qword(ovt - 8, &ti) && ti &&
                            p2_read_qword(ti + 8, &namep) && namep) {
                            for (int c = 0; c < 39; c++) {
                                unsigned char ch = 0;
                                if (!p2_hle_guest_pointer(namep + (uint64_t)c, 1))
                                    break;
                                ch = *(const unsigned char *)(uintptr_t)(namep + (uint64_t)c);
                                rn[c] = (char)ch;
                                rn[c + 1] = '\0';
                                if (!ch)
                                    break;
                            }
                        }
                        snprintf(line, sizeof(line),
                                 "[title] req[%u] obj=0x%llx vt=0x%llx name=%s vt+0x10=0x%llx "
                                 "obj+0x14=%u widget=0x%llx wvt=0x%llx wparent=0x%llx "
                                 "w54=%u w58=%u w5c=%u\n",
                                 k, (unsigned long long)obj, (unsigned long long)ovt, rn,
                                 (unsigned long long)slot, s14, (unsigned long long)(obj + 0x18),
                                 (unsigned long long)w18, (unsigned long long)wp, s54, s58, s5c);
                        write_str(line);
                    }
                }
            }
            /* The pending pointer and the ready byte both decide the gate, so the watch covers the
             * manager span that holds them (+0x80 pending through +0x98), and every report prints
             * its offset from the object it watched. */
            p2_watch_write_obj((uintptr_t)(mgr + 0x80), 0x18);
        }
        /* P2_GATE_WATCH=1: at the membership compare (guest 0x2ad5f2, cmp 0x60(%r15),%rbx) record the walker's
         * own registers and both compared objects, so the reason the landed element differs from the selector is
         * data rather than inference. Read-only. */
        if (getenv("P2_GATE_WATCH") &&
            (g_brk[i].host - (uintptr_t)g_image->base) == 0x2ad5f2) {
            uint64_t r14v = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R14];
            uint64_t r15v = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R15];
            uint64_t rbxv = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBX];
            uint64_t sel = 0, rbx0 = 0, sel0 = 0, r14_80 = 0, r14_88 = 0, r14_c8 = 0;
            p2_read_qword(r15v + 0x60, &sel);
            p2_read_qword(rbxv, &rbx0);
            p2_read_qword(sel, &sel0);
            p2_read_qword(r14v + 0x80, &r14_80);
            p2_read_qword(r14v + 0xc8, &r14_c8);
            if (p2_hle_guest_pointer(r14v + 0x88, 1))
                r14_88 = *(const unsigned char *)(uintptr_t)(r14v + 0x88);
            snprintf(line, sizeof(line),
                     "[gate] cmp r14=0x%llx r15=0x%llx rbx=0x%llx sel[r15+0x60]=0x%llx eq=%d "
                     "rbx->0=0x%llx sel->0=0x%llx r14+0x80=0x%llx r14+0x88=%llu r14+0xc8=0x%llx\n",
                     (unsigned long long)r14v, (unsigned long long)r15v, (unsigned long long)rbxv,
                     (unsigned long long)sel, sel == rbxv, (unsigned long long)rbx0, (unsigned long long)sel0,
                     (unsigned long long)r14_80, (unsigned long long)r14_88, (unsigned long long)r14_c8);
            write_str(line);
        }
        const uintptr_t site = g_brk[i].host - (uintptr_t)g_image->base;
        int seen = 0;
        for (int k = 0; k < P2_BREAK_MAX; k++)
            if (g_brk_seen_addr[k] == site) {
                seen = 1;
                break;
            }
        if (!seen) {
            for (int k = 0; k < P2_BREAK_MAX; k++) {
                if (!g_brk_seen_addr[k]) {
                    g_brk_seen_addr[k] = site;
                    g_brk_seen_rax[k] =
                        (unsigned long long)(uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RAX];
                    g_brk_seen_rdi[k] =
                        (unsigned long long)(uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
                    break;
                }
            }
        }
        uc->uc_mcontext.gregs[REG_RIP] = (greg_t)g_brk[i].host;
        g_brk[i].hits++;
        if (g_brk[i].hits >= g_brk_hit_cap) {
            g_brk[i].host = 0; /* cap reached: leave the original byte and run on */
        } else {
            g_brk[i].step_tid = trap_tid;
            g_brk[i].stepping = 1;
            uc->uc_mcontext.gregs[REG_EFL] |= (greg_t)0x100;
        }
        fs_set(guest_fs);
        return 1;
    }
    return 0;
}

P2_NO_STACK_PROTECTOR static void fault_handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = (ucontext_t *)ctx;
    char line[1024];
    char where[256];
    char ipwhere[256];
    if (p2_break_handle(sig, uc, (unsigned long long)uc->uc_mcontext.gregs[REG_RIP]))
        return;

    /* An INT3 site is handled before anything else and without touching FS: the
     * guest resumes exactly as it was interrupted. Switching FS here (as the fatal
     * report path needs to) and then putting it back was itself the perturbation -
     * measured: the same trap costs 6 log lines with the FS switch and ends the run,
     * without it the run reaches 4.19 M imports. */
    if (int3_handle(sig, uc, (unsigned long long)uc->uc_mcontext.gregs[REG_RIP]))
        return;

    uint64_t host = fs_get();
    restore_host_fs();

    unsigned long long ip = 0;
    unsigned long long rbp = 0;
    unsigned long long rsp = 0;
#if defined(__x86_64__)
    ip = (unsigned long long)uc->uc_mcontext.gregs[REG_RIP];
    rbp = (unsigned long long)uc->uc_mcontext.gregs[REG_RBP];
    rsp = (unsigned long long)uc->uc_mcontext.gregs[REG_RSP];
#endif
#if defined(__x86_64__)
    if (g_code_count_page && sig == SIGSEGV &&
        p2_code_count_crossing(ip, (unsigned long long)(uintptr_t)si->si_addr,
                               (unsigned long long)g_code_count_page)) {
        /* An instruction that starts before the armed page and crosses into it: the fetch
         * faults at the page's first byte while RIP is still in the previous page. Give the
         * page execute for exactly this instruction, single-step it, and let the SIGTRAP
         * handler re-arm. It is not a hit, and it must not end the run. */
        g_code_count_crosses++;
        mprotect((void *)g_code_count_page, 0x1000, PROT_READ | PROT_EXEC);
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100; /* TF: trap after this instruction */
        g_code_count_step = 1;
        fs_set(host);
        return;
    }
    if (g_code_count_page && sig == SIGSEGV && (uintptr_t)ip >= g_code_count_page &&
        (uintptr_t)ip < g_code_count_page + 0x1000) {
        /* P2_GATE_SEQ=1: follow the gate-byte writer arms in order. All four live on the same armed page,
         * so widening this one condition gives every hit a shared, monotonic index. Read-only. */
        static int gate_seq_on = -1;
        if (gate_seq_on < 0)
            gate_seq_on = getenv("P2_GATE_SEQ") ? 1 : 0;
        uintptr_t gcoff = (uintptr_t)ip - (uintptr_t)g_image->base;
        int gate_seq_want = gate_seq_on && (gcoff == 0x2ad552 || gcoff == 0x2ad568 ||
                                           gcoff == 0x2ad606 || gcoff == 0x2ad5fa);
        if ((uintptr_t)ip != g_code_count_target && !gate_seq_want)
            g_code_count_offtarget++;
        if (((uintptr_t)ip == g_code_count_target || gate_seq_want) &&
            (g_code_count_max == 0u || g_code_count_hits < g_code_count_max)) {
            g_code_count_hits++;
            g_code_count_last_rdi = (uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
            /* Counting must be cheap. The detailed line and the peeks cost a 200-byte write
             * and a dozen guest reads per hit; on a per-frame function that cost changed the
             * thing being measured (it is why an armed hot page looked like a 0.44 Hz app
             * tick). The first three hits print; the rest are counted silently and the total
             * is stated once in the summary. P2_CODE_COUNT_ALL=1 prints every hit again. */
            static int cc_all = -1;
            if (cc_all < 0) {
                const char *e = getenv("P2_CODE_COUNT_ALL");
                cc_all = e && *e && *e != '0';
            }
            const int cc_verbose = cc_all || g_code_count_hits <= 3u || gate_seq_want;
            unsigned cc_msg_type = 0;
            {
                uint64_t mp = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RSI];
                if (mp && p2_hle_guest_pointer(mp + 8, 4))
                    memcpy(&cc_msg_type, (const void *)(uintptr_t)(mp + 8), sizeof(cc_msg_type));
            }
            /* The membership compare's own registers: r14 is `this`, r15 the manager whose +0x60 is the
             * selector. Printed on the same repeated line so the order of calls in one frame is visible
             * (r14+0x80 is the other arm that forces 1). Read-only, only when P2_CODE_COUNT is armed. */
            uint64_t cc14 = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R14];
            uint64_t cc15 = (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_R15];
            uint64_t ccsel = 0, cc80 = 0, cc88 = 0;
            p2_read_qword(cc15 + 0x60, &ccsel);
            p2_read_qword(cc14 + 0x80, &cc80);
            if (p2_hle_guest_pointer(cc14 + 0x88, 1))
                cc88 = *(const unsigned char *)(uintptr_t)(cc14 + 0x88);
            snprintf(line, sizeof(line),
                     "[gate] code count %u at 0x%llx: rdi=0x%llx rsi=0x%llx rdx=0x%llx "
                     "rcx=0x%llx rax=0x%llx rbx=0x%llx ret=0x%llx, thread %ld msg.type=0x%x "
                     "r14=0x%llx r15=0x%llx sel=0x%llx eq=%d r14+0x80=0x%llx r14+0x88=%llu\n",
                     g_code_count_hits, (unsigned long long)(uintptr_t)ip,
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RDI],
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RSI],
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RDX],
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RCX],
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RAX],
                     (unsigned long long)uc->uc_mcontext.gregs[REG_RBX],
                     (unsigned long long)(*(const uint64_t *)(uintptr_t)
                                              uc->uc_mcontext.gregs[REG_RSP]),
                     (long)syscall(SYS_gettid),
                     /* The dispatcher's rsi is the message it is about to hand to the
                      * screen; its type is what decides which branch runs, so it is the
                      * number this counter exists to see repeatedly. */
                     (unsigned)cc_msg_type, (unsigned long long)cc14, (unsigned long long)cc15,
                     (unsigned long long)ccsel, ccsel == (uint64_t)(uintptr_t)uc->uc_mcontext.gregs[REG_RBX],
                     (unsigned long long)cc80, (unsigned long long)cc88);
            if (cc_verbose)
                write_str(line);
            /* P2_CODE_COUNT_PEEK=1: the first four qwords at rdi, so the object a state
             * machine is testing can be named by its vtable without a second run (the heap
             * address changes every time). */
            {
                static int peek = -1;
                if (peek < 0) {
                    const char *e = getenv("P2_CODE_COUNT_PEEK");
                    peek = e && *e && *e != '0';
                }
                uint64_t arg = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
                /* The guest's own allocator hands out host heap, which is not inside the
                 * image or stack range, so the pointer range check would reject the very
                 * object being asked about; a live `this` is aligned and mapped. */
                if (cc_verbose && peek && arg > 0x10000 && (arg & 7u) == 0) {
                    uint64_t w[4];
                    memcpy(w, (const void *)(uintptr_t)arg, sizeof(w));
                    snprintf(line, sizeof(line),
                             "[gate] code count %u peek [0x%llx] = %llx %llx %llx %llx\n",
                             g_code_count_hits, (unsigned long long)arg,
                             (unsigned long long)w[0], (unsigned long long)w[1],
                             (unsigned long long)w[2], (unsigned long long)w[3]);
                    write_str(line);
                }
                /* P2_CODE_COUNT_PEEK_OFF=<hex>: eight qwords at rdi+off, for the fields of
                 * the object a hit sits in that the first four qwords do not reach. */
                static uintptr_t peek_off = 0;
                static int peek_off_init = 0;
                if (!peek_off_init) {
                    const char *e = getenv("P2_CODE_COUNT_PEEK_OFF");
                    peek_off = (e && *e) ? (uintptr_t)strtoull(e, NULL, 16) : 0;
                    peek_off_init = 1;
                }
                if (cc_verbose && peek_off && arg > 0x10000 && (arg & 7u) == 0) {
                    uint64_t w[8];
                    memcpy(w, (const void *)(uintptr_t)(arg + peek_off), sizeof(w));
                    snprintf(line, sizeof(line),
                             "[gate] code count %u peek+0x%llx [0x%llx] = %llx %llx %llx %llx "
                             "%llx %llx %llx %llx\n",
                             g_code_count_hits, (unsigned long long)peek_off,
                             (unsigned long long)(arg + peek_off),
                             (unsigned long long)w[0], (unsigned long long)w[1],
                             (unsigned long long)w[2], (unsigned long long)w[3],
                             (unsigned long long)w[4], (unsigned long long)w[5],
                             (unsigned long long)w[6], (unsigned long long)w[7]);
                    write_str(line);
                }
                /* P2_CODE_COUNT_PEEK_REG=<reg>[:<hex off>]: eight qwords at a register instead
                 * of rdi. A copy/push helper takes the vector it appends to in rdi and the
                 * element it copies in rsi, so "is the list it copies from empty?" is a
                 * question about rsi and cannot be asked with the rdi-based peeks. */
                static int peek_reg_init = 0;
                static int peek_reg = -1;
                static uintptr_t peek_reg_off = 0;
                if (!peek_reg_init) {
                    const char *e = getenv("P2_CODE_COUNT_PEEK_REG");
                    if (e && *e) {
                        static const struct { const char *name; int reg; } regs[] = {
                            {"rdi", REG_RDI}, {"rsi", REG_RSI}, {"rdx", REG_RDX},
                            {"rcx", REG_RCX}, {"rax", REG_RAX}, {"rbx", REG_RBX},
                        };
                        const char *colon = strchr(e, ':');
                        size_t n = colon ? (size_t)(colon - e) : strlen(e);
                        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
                            if (strlen(regs[i].name) == n && !strncmp(regs[i].name, e, n))
                                peek_reg = regs[i].reg;
                        if (colon)
                            peek_reg_off = (uintptr_t)strtoull(colon + 1, NULL, 16);
                    }
                    peek_reg_init = 1;
                }
                if (peek_reg >= 0) {
                    uintptr_t where = (uintptr_t)uc->uc_mcontext.gregs[peek_reg] + peek_reg_off;
                    if (where > 0x10000 && (where & 7u) == 0) {
                        uint64_t w[8];
                        memcpy(w, (const void *)(uintptr_t)where, sizeof(w));
                        snprintf(line, sizeof(line),
                                 "[gate] code count %u peek reg+0x%llx [0x%llx] = %llx %llx %llx %llx "
                                 "%llx %llx %llx %llx\n",
                                 g_code_count_hits, (unsigned long long)peek_reg_off,
                                 (unsigned long long)where,
                                 (unsigned long long)w[0], (unsigned long long)w[1],
                                 (unsigned long long)w[2], (unsigned long long)w[3],
                                 (unsigned long long)w[4], (unsigned long long)w[5],
                                 (unsigned long long)w[6], (unsigned long long)w[7]);
                        write_str(line);
                    }
                }
                /* P2_CODE_COUNT_PEEK_PTR=<hex off>[:<hex extra>]: follow the pointer stored
                 * at rdi+off (adding `extra`) and read eight qwords there. The screen
                 * table and other registries are reached through one heap indirection whose
                 * address changes every run, so the pointer has to be followed live. */
                static uintptr_t peek_ptr = 0, peek_ptr_extra = 0;
                static int peek_ptr_init = 0;
                if (!peek_ptr_init) {
                    const char *e = getenv("P2_CODE_COUNT_PEEK_PTR");
                    if (e && *e) {
                        char *endp = NULL;
                        peek_ptr = (uintptr_t)strtoull(e, &endp, 16);
                        if (endp && (*endp == ':' || *endp == ','))
                            peek_ptr_extra = (uintptr_t)strtoull(endp + 1, NULL, 16);
                    }
                    peek_ptr_init = 1;
                }
                if (peek_ptr && arg > 0x10000 && (arg & 7u) == 0) {
                    uintptr_t follow = 0;
                    memcpy(&follow, (const void *)(uintptr_t)(arg + peek_ptr), sizeof(follow));
                    if (follow > 0x10000 && p2_hle_guest_pointer(follow + peek_ptr_extra, 0x40)) {
                        uint64_t w[8];
                        memcpy(w, (const void *)(uintptr_t)(follow + peek_ptr_extra), sizeof(w));
                        snprintf(line, sizeof(line),
                                 "[gate] code count %u peek ptr[+0x%llx]=0x%llx [+0x%llx] = %llx %llx "
                                 "%llx %llx %llx %llx %llx %llx\n",
                                 g_code_count_hits, (unsigned long long)peek_ptr,
                                 (unsigned long long)follow, (unsigned long long)peek_ptr_extra,
                                 (unsigned long long)w[0], (unsigned long long)w[1],
                                 (unsigned long long)w[2], (unsigned long long)w[3],
                                 (unsigned long long)w[4], (unsigned long long)w[5],
                                 (unsigned long long)w[6], (unsigned long long)w[7]);
                        write_str(line);
                    }
                }
                /* P2_CODE_COUNT_PEEK_ADDR=<hex guest>: read that address at the hit. The
                 * image's pointer tables are filled by the loader's relocations, so the
                 * file shows zeros where a vtable entry lives; only a read after the
                 * relocations are applied says what the guest will actually call. */
                static uintptr_t peek_addr = 0;
                static int peek_addr_init = 0;
                if (!peek_addr_init) {
                    const char *e = getenv("P2_CODE_COUNT_PEEK_ADDR");
                    peek_addr = (e && *e) ? (uintptr_t)strtoull(e, NULL, 16) : 0;
                    peek_addr_init = 1;
                }
                if (peek_addr && p2_hle_guest_pointer(peek_addr, 0x40)) {
                    uint64_t w[8];
                    memcpy(w, (const void *)peek_addr, sizeof(w));
                    snprintf(line, sizeof(line),
                             "[gate] code count %u peek [0x%llx] = %llx %llx %llx %llx %llx %llx "
                             "%llx %llx\n",
                             g_code_count_hits, (unsigned long long)peek_addr,
                             (unsigned long long)w[0], (unsigned long long)w[1],
                             (unsigned long long)w[2], (unsigned long long)w[3],
                             (unsigned long long)w[4], (unsigned long long)w[5],
                             (unsigned long long)w[6], (unsigned long long)w[7]);
                    write_str(line);
                }
            }
                /* P2_PEEK_SCAN=<hex start>:<hex qword count>:<hex want>: report every
                 * qword in the range whose value equals `want`. Function pointers live in
                 * relocated data (vtables, delegate tables) that the file shows as zeros, so
                 * this is how a virtual slot or callback entry for a known guest address is
                 * located after the loader has filled it in. */
                static uintptr_t scan_base = 0, scan_count = 0, scan_want = 0;
                static int scan_init = 0;
                if (!scan_init) {
                    const char *e = getenv("P2_PEEK_SCAN");
                    if (e && *e) {
                        char *endp = NULL;
                        scan_base = (uintptr_t)strtoull(e, &endp, 16);
                        if (endp && (*endp == ':' || *endp == ','))
                            scan_count = (uintptr_t)strtoull(endp + 1, &endp, 16);
                        if (endp && (*endp == ':' || *endp == ','))
                            scan_want = (uintptr_t)strtoull(endp + 1, NULL, 16);
                    }
                    scan_init = 1;
                }
                for (uintptr_t i = 0; i < scan_count; i++) {
                    uintptr_t a = scan_base + i * 8;
                    if (!p2_hle_guest_pointer(a, 8)) {
                        break;
                    }
                    if (*(const uint64_t *)a == (uint64_t)scan_want) {
                        snprintf(line, sizeof(line),
                                 "[gate] scan [0x%llx] = %llx (+0x%llx)\n",
                                 (unsigned long long)a, (unsigned long long)scan_want,
                                 (unsigned long long)(a - scan_base));
                        write_str(line);
                    }
                }
            /* A cap of 0 means "count every hit". Without the `g_code_count_max &&` guard this
             * read `0 >= 0` and disarmed the probe on its first hit, so an uncapped run reported
             * exactly one hit for an address that runs every frame (0x39e6d3: 1 hit in 18 s at
             * 56.2 flips/s). */
            if (g_code_count_max && g_code_count_hits >= g_code_count_max) {
                mprotect((void *)g_code_count_page, 0x1000, PROT_READ | PROT_EXEC);
                g_code_count_page = 0;
                fs_set(host);
                return;
            }
            goto count_step;
        }
    count_step:
        mprotect((void *)g_code_count_page, 0x1000, PROT_READ | PROT_EXEC);
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100; /* TF: trap after this instruction */
        g_code_count_step = 1;
        fs_set(host);
        return;
    }
    if (g_code_probe_page && sig == SIGSEGV && (uintptr_t)ip >= g_code_probe_page &&
        (uintptr_t)ip < g_code_probe_page + 0x1000) {
        /* One-shot fetch breakpoint: the page was made non-executable, so the first thread
         * to execute inside it lands here. The return address the guest pushed names the
         * caller, which is what "who calls this function" needs. */
        uint64_t caller = 0;
        memcpy(&caller, (void *)(uintptr_t)rsp, 8);
        char lab[160], lab2[160];
        p2_guest_label(g_image, ip, lab, sizeof(lab));
        p2_guest_label(g_image, caller, lab2, sizeof(lab2));
        snprintf(line, sizeof(line),
                 "[gate] code probe hit: %s, thread %ld, caller %s (0x%llx)\n", lab,
                 (long)syscall(SYS_gettid), lab2, (unsigned long long)caller);
        write_str(line);
        mprotect((void *)g_code_probe_page, 0x1000, PROT_READ | PROT_EXEC);
        g_code_probe_page = 0;
        fs_set(host); /* same reason: the guest resumes here */
        return;
    }
    if (g_watch_page && sig == SIGSEGV &&
        ((uintptr_t)si->si_addr & ~(uintptr_t)0xfff) >= g_watch_lo_page &&
        ((uintptr_t)si->si_addr & ~(uintptr_t)0xfff) < (g_watch_hi_page ? g_watch_hi_page
                                                                         : g_watch_lo_page + 4096u)) {
        unsigned long long guest = 0;
        if (g_image && ip >= (unsigned long long)(uintptr_t)g_image->base)
            guest = ip - (unsigned long long)(uintptr_t)g_image->base;
        const uintptr_t wa = (uintptr_t)si->si_addr;
        const int want = (!g_watch_obj_lo || (wa >= g_watch_obj_lo && wa < g_watch_obj_hi));
        if (want && g_watch_reports < 16) {
            g_watch_reports++;
            const char *act = p2_guest_active_import();
            snprintf(line, sizeof(line),
                     "[gate] write 0x%llx (+0x%llx of the watched object) by thread %ld at rip "
                     "0x%llx (guest 0x%llx)%s%s\n",
                     (unsigned long long)(uintptr_t)si->si_addr,
                     g_watch_obj_lo ? (unsigned long long)(wa - g_watch_obj_lo) : 0ull,
                     (long)syscall(SYS_gettid), ip, guest,
                     act[0] ? " during " : "", act[0] ? act : "");
            write_str(line);
            /* The store's own address names the setter; its caller is what decides to call it.
             * The frame chain is the only way to that decision without a symbol table, so it is
             * printed with every reported store. */
            {
                uint64_t fp = p2_guest_last_rbp();
                write_str("[gate]   caller chain:");
                for (int depth = 0; depth < 8 && fp && p2_hle_guest_pointer(fp, 16); depth++) {
                    uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
                    uint64_t nxt = *(const uint64_t *)(uintptr_t)fp;
                    snprintf(line, sizeof(line), " [%d] 0x%llx", depth, (unsigned long long)ret);
                    write_str(line);
                    if (!nxt || nxt <= fp)
                        break;
                    fp = nxt;
                }
                write_str("\n");
            }
        }
        if (g_watch_reports >= 16) {
            /* The log is complete. Keeping the page read-only would trap every store into it
             * for the rest of the run, and a page of live engine objects is written every
             * frame: disarm instead of starving the guest. */
            mprotect((void *)g_watch_lo_page, (size_t)(g_watch_hi_page - g_watch_lo_page),
                     PROT_READ | PROT_WRITE);
            g_watch_page = 0;
            g_watch_lo_page = g_watch_hi_page = 0;
            g_watch_step = 0;
            return;
        }
        mprotect((void *)g_watch_lo_page, (size_t)(g_watch_hi_page - g_watch_lo_page),
                 PROT_READ | PROT_WRITE);
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100; /* TF: trap after this instruction */
        g_watch_step = 1;
        return;
    }
    /* Any trap while a page is counted is ours, whether or not the shared step flag still says
     * so: two guest threads can fault and step inside the same window and the first one's trap
     * clears the flag, which used to let the second trap fall through as a fatal signal. Same
     * defect and same fix as the write watch below, whose comment records the measured exit 133
     * (2026-12-08 (kw): the count probe died with exit 139 on pages every-frame code runs in). */
    if (g_code_count_page && sig == SIGTRAP) {
        g_code_count_step = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        mprotect((void *)g_code_count_page, 0x1000, PROT_READ);
        return;
    }
    int range_step = -1;
    uintptr_t range_step_page = 0;
    if (sig == SIGTRAP && p2_range_page_step_take(&range_step, &range_step_page)) {
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        if (range_step >= 0 && range_step < P2_WRITE_RANGES &&
            g_write_ranges[range_step].armed && g_write_ranges[range_step].repeat &&
            g_write_ranges[range_step].stores < 64)
            mprotect((void *)range_step_page, 4096, PROT_READ);
        else
            mprotect((void *)range_step_page, 4096, PROT_READ | PROT_WRITE);
        return;
    }
    if (sig == SIGTRAP && g_range_step >= 0) {
        const int i = g_range_step;
        const uintptr_t a = g_range_step_addr;
        g_range_step = -1;
        g_range_step_addr = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        unsigned long long val = 0;
        if (g_write_ranges[i].armed && a >= g_write_ranges[i].first &&
            a + 8 <= g_write_ranges[i].last)
            memcpy(&val, (void *)a, 8);
        else if (g_write_ranges[i].armed && a >= g_write_ranges[i].first &&
                 a < g_write_ranges[i].last)
            memcpy(&val, (void *)a, (size_t)(g_write_ranges[i].last - a));
        /* Only a store inside the watched span is this watch's business: the page can hold other
         * fields of the same object, and reporting their values would bury the one field asked about. */
        const int in_range = g_write_ranges[i].armed && a >= g_write_ranges[i].first &&
                             a < g_write_ranges[i].last;
        if (in_range) {
            char l3[224];
            snprintf(l3, sizeof(l3), "[writewatch] %s: store %llu value 0x%llx at 0x%llx (+0x%llx)\n",
                     g_write_ranges[i].tag ? g_write_ranges[i].tag : "range",
                     (unsigned long long)g_write_ranges[i].stores, val, (unsigned long long)a,
                     (unsigned long long)(a - g_write_ranges[i].first));
            write_str(l3);
        }
        const uint64_t chained =
            g_write_ranges[i].armed ? p2_chain_target(val, g_write_ranges[i].chain_off) : 0;
        if (in_range && g_write_ranges[i].armed && g_write_ranges[i].chain_off >= 0 && chained &&
            p2_hle_guest_pointer((uintptr_t)chained, 8)) {
            char tag2[40];
            snprintf(tag2, sizeof(tag2), "%s+0x%x", g_write_ranges[i].tag ? g_write_ranges[i].tag : "range",
                     (unsigned)g_write_ranges[i].chain_off);
            if (p2_watch_write_range_chain((uintptr_t)chained, 8, tag2, -1))
                write_str("[writewatch] chained from the stored pointer\n");
        }
        /* Protect the page again so a later store into it is reported too: the point of this watch is
         * the whole history of a field, not only its first store. */
        if (g_write_ranges[i].armed)
            mprotect((void *)(a & ~(uintptr_t)0xfff), 4096, PROT_READ);
        return;
    }
    if (g_watch_page && sig == SIGTRAP) {
        /* Two guest threads can fault and step inside the same window, and the first one's trap
         * clears the shared step flag; requiring it here let the second trap through as a fatal
         * SIGTRAP (a 25 s branched run exited 133 this way). Any trap while a page is watched is
         * ours, so clear TF and re-protect regardless of the flag. */
        g_watch_step = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        mprotect((void *)g_watch_lo_page, (size_t)(g_watch_hi_page - g_watch_lo_page), PROT_READ);
        return;
    }
    if (sig == SIGSEGV && si->si_addr) {
        uintptr_t a = (uintptr_t)si->si_addr;
        for (int i = 0; i < P2_WRITE_RANGES; i++) {
            if (!g_write_ranges[i].armed)
                continue;
            uintptr_t page = a & ~(uintptr_t)0xfff;
            if (page < g_write_ranges[i].lo || page >= g_write_ranges[i].hi)
                continue;
            if (a >= g_write_ranges[i].first && a < g_write_ranges[i].last) {
                unsigned long long guest = 0;
                if (g_image && ip >= (unsigned long long)(uintptr_t)g_image->base) {
                    guest = ip - (unsigned long long)(uintptr_t)g_image->base;
                }
                unsigned long long caller = 0;
                if (g_image) {
                    memcpy(&caller, (void *)(uintptr_t)rsp, 8);
                    if (caller >= (unsigned long long)(uintptr_t)g_image->base)
                        caller -= (unsigned long long)(uintptr_t)g_image->base;
                }
                unsigned long long off = (unsigned long long)(a - g_write_ranges[i].first);
                const char *act = p2_guest_active_import();
                if (g_write_ranges[i].stores == 0) {
                    g_write_ranges[i].f_draw = p2_gpu_draws();
                    g_write_ranges[i].f_packet = p2_gpu_packets();
                    g_write_ranges[i].f_guest = guest;
                    g_write_ranges[i].f_caller = p2_guest_active_caller();
                    g_write_ranges[i].f_off = off;
                    /* Only the export's name is kept: its argument list contains host pointers
                     * (a heap source, a thread id) that differ in every run, and the identity of a
                     * writer is its code site and destination, not those. */
                    size_t n = 0;
                    while (act && act[n] && act[n] != '(' &&
                           n + 1 < sizeof(g_write_ranges[i].f_import)) {
                        g_write_ranges[i].f_import[n] = act[n];
                        n++;
                    }
                    g_write_ranges[i].f_import[n] = 0;
                    g_write_ranges[i].min_off = off;
                    g_write_ranges[i].max_off = off;
                }
                if (off < g_write_ranges[i].min_off)
                    g_write_ranges[i].min_off = off;
                if (off > g_write_ranges[i].max_off)
                    g_write_ranges[i].max_off = off;
                g_write_ranges[i].stores++;
                if (g_write_ranges[i].reports < 8) {
                    g_write_ranges[i].reports++;
                    /* The store may be taken by host code (the HLE libc.memcpy that performs the
                     * guest's copy) or by the guest image itself, so both instruction pointers are
                     * labelled in guest terms when they are inside the image and as host addresses
                     * when they are not. */
                    char lab[128] = "?", lab2[128] = "?";
                    if (g_image) {
                        p2_guest_label(g_image, ip, lab, sizeof(lab));
                        p2_guest_label(g_image, caller, lab2, sizeof(lab2));
                    }
                    /* No thread id, draw counter or argument list here: those are observations of
                     * how threads interleaved, not the writer's identity. The destination, the
                     * offset and the guest site are the same in every run. */
                    snprintf(line, sizeof(line),
                             "[writewatch] %s: store %llu at 0x%llx (offset 0x%llx of 0x%llx), at "
                             "%s, caller %s, during %s from guest 0x%llx\n",
                             g_write_ranges[i].tag ? g_write_ranges[i].tag : "range",
                             g_write_ranges[i].stores, (unsigned long long)a, off,
                             (unsigned long long)(g_write_ranges[i].last - g_write_ranges[i].first),
                             lab, lab2,
                             g_write_ranges[i].f_import[0] ? g_write_ranges[i].f_import : "unknown",
                             g_write_ranges[i].f_caller);
                    write_str(line);
                    /* `P2_WATCH_BT=1`: the guest frame chain at the first reported stores. A store
                     * taken by an HLE libc call hides its caller one frame up, so the function that
                     * performs the write has to be named together with the frames that called it. */
                    {
                        static int want_bt = -1;
                        if (want_bt < 0)
                            want_bt = getenv("P2_WATCH_BT") != NULL;
                        if (want_bt) {
                            char bt[192];
                            uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
                            for (unsigned k = 0; k < 12u && rbp; k++) {
                                if (!p2_hle_guest_pointer((uintptr_t)rbp, 16))
                                    break;
                                const uint64_t next = *(const uint64_t *)(uintptr_t)rbp;
                                const uint64_t ret = *(const uint64_t *)(uintptr_t)(rbp + 8);
                                unsigned long long goff = 0;
                                if (g_image && ret >= (unsigned long long)(uintptr_t)g_image->base)
                                    goff = ret - (unsigned long long)(uintptr_t)g_image->base;
                                snprintf(bt, sizeof(bt),
                                         "[writewatch]   frame %u rbp 0x%llx ret 0x%llx (guest 0x%llx)\n",
                                         k, (unsigned long long)rbp, (unsigned long long)ret, goff);
                                write_str(bt);
                                if (next <= rbp)
                                    break;
                                rbp = next;
                            }
                        }
                    }
                }
            }
            /* The store has not run yet, so its value is read from the source register the instruction
             * names (`store_value_at`): no single step, no window in which the page is writable while
             * guest code runs beside the watch. Measured 2026-12-13 (jk): the stepped form could not see
             * a store that landed during its own single-step window. */
            if (a >= g_write_ranges[i].first && a < g_write_ranges[i].last) {
                uint64_t val = 0;
                const int known = store_value_at(ip, uc->uc_mcontext.gregs, &val);
                unsigned long long gsite = 0;
                if (g_image && ip >= (unsigned long long)(uintptr_t)g_image->base)
                    gsite = ip - (unsigned long long)(uintptr_t)g_image->base;
                const char *where = (g_image && ip >= (unsigned long long)(uintptr_t)g_image->base)
                                        ? "guest"
                                        : "port";
                char l4[256];
                const int disp = p2_store_disp8((const unsigned char *)(uintptr_t)ip);
                snprintf(l4, sizeof(l4),
                         "[writewatch] %s: store %llu at 0x%llx value %s0x%llx (%s RIP 0x%llx, guest "
                         "0x%llx, field +0x%x of the store's base)\n",
                         g_write_ranges[i].tag ? g_write_ranges[i].tag : "range",
                         (unsigned long long)g_write_ranges[i].stores, (unsigned long long)a,
                         known ? "" : "?", (unsigned long long)val, where,
                         (unsigned long long)ip, gsite, disp < 0 ? 0 : disp);
                write_str(l4);
                /* Protect the page again so the whole history of the field is reported, up to a cap:
                 * past it the page stays writable, because a live engine page cannot be trapped
                 * forever without starving the guest. */
                if (g_write_ranges[i].repeat && g_write_ranges[i].stores < 64)
                    mprotect((void *)page, 4096, PROT_READ);
                else
                    mprotect((void *)page, 4096, PROT_READ | PROT_WRITE);
                fs_set(host); /* the guest resumes at the faulting instruction */
            } else {
                /* A store into the same page but outside the watched span: the page must go back to
                 * read/write, or the guest retries this store and faults forever. Measured 2026-12-13
                 * (jm): the page-holding watch on one field left the page read-only here and the run
                 * took 0 flips in 26 s (out/logs/jm1.log), because the driver's other fields share the
                 * page with the watched word. */
                if (g_write_ranges[i].repeat && g_write_ranges[i].stores < 64) {
                    /* Let this one store through and take the page back on the trap, so the watched
                     * field keeps trapping while the page's other fields keep running. */
                    mprotect((void *)page, 4096, PROT_READ | PROT_WRITE);
                    uc->uc_mcontext.gregs[REG_EFL] |= 0x100;
                    p2_range_page_step_set(i, page);
                    fs_set(host);
                    return;
                }
                mprotect((void *)page, 4096, PROT_READ | PROT_WRITE);
                fs_set(host); /* the guest resumes at the faulting instruction */
            }
            return;
        }
    }
#endif
    if (g_run_ended) {
        /* The harness already reported its timeout and is ending the run while
         * guest threads still execute; those threads then touch state the
         * shutdown is taking apart. That is not the guest's path, so it must not
         * be reported as the run's stop or as a crash (exit status 139). */
        static const char late[] =
            "[boot] a guest thread faulted while the harness was ending the run; the run's stop is "
            "the timeout above\n";
        write_str(late);
        /* The count belongs to the run that just ended, and this path is exactly where it used to
         * be lost: the thread that faults here is usually executing inside the armed page, which
         * is the code under measurement. Print it before exiting so the number is never silent. */
        if (g_code_count_target) {
            char cl[192];
            p2_code_count_format(cl, sizeof(cl), g_code_count_hits,
                                 (unsigned long long)(g_code_count_target -
                                      (g_image ? (uint64_t)(uintptr_t)g_image->base : 0)),
                                 g_code_count_max, (unsigned long long)g_code_count_last_rdi);
            write_str(cl);
            char pl[256];
            p2_code_count_page_format(pl, sizeof(pl), (unsigned long long)g_code_count_page_armed,
                                      g_code_count_offtarget);
            write_str(pl);
        }
        _exit(0);
    }

    char fault_sym_name[96] = "?";
    unsigned long long fault_sym_off = 0;
    {
        Dl_info ri;
        memset(&ri, 0, sizeof(ri));
        if (dladdr((void *)(uintptr_t)ip, &ri) && ri.dli_sname) {
            snprintf(fault_sym_name, sizeof(fault_sym_name), "%s", ri.dli_sname);
            fault_sym_off = (unsigned long long)((const char *)(uintptr_t)ip -
                                                 (const char *)ri.dli_saddr);
        } else if (ri.dli_fname) {
            snprintf(fault_sym_name, sizeof(fault_sym_name), "%s", ri.dli_fname);
        }
    }

    const char *sig_name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS"
                          : sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE"
                          : sig == SIGTRAP ? "SIGTRAP" : sig == SIGSYS ? "SIGSYS"
                          : sig == SIGALRM ? "SIGALRM" : "signal";
    if (sig == SIGALRM) {
        /* Counting is over once the alarm fires, so give the armed page its execute permission
         * back before the report walks the guest state. Leaving it fetch-protected made a guest
         * thread that is still running inside the measured page fault during the report, and that
         * fault replaced the whole report (2026-12-09: P2_CODE_COUNT on 0x403470cd ended with
         * "a guest thread faulted while the harness was ending the run" and no summary). */
        if (g_code_count_page)
            mprotect((void *)g_code_count_page, 0x1000, PROT_READ | PROT_EXEC);
        if (g_code_probe_page)
            mprotect((void *)g_code_probe_page, 0x1000, PROT_READ | PROT_EXEC);
        /* The timeout says where the guest still is: a loop that stops calling
         * imports looks exactly like a hang, and its rip names the spin. */
        p2_guest_label(g_image, ip, ipwhere, sizeof(ipwhere));
        const char *act = p2_guest_active_import();
        snprintf(line, sizeof(line),
                 "\n[boot] still running after %d s —\n"
                 "       the entry point does not crash on its own (%d import call(s), %d syscall(s) "
                 "trapped)\n"
                 "       still at rip 0x%llx (%s), rsp 0x%llx rbp 0x%llx\n"
                 "       last import: %s%s%s\n",
                 g_timeout_seconds, g_imports_seen, g_syscalls_seen, ip, ipwhere, rsp, rbp,
                 act[0] ? "in " : "", act[0] ? act : "none",
                 act[0] ? " (blocked inside the HLE call)" : "");
        write_str(line);
        report_backtrace(rbp, rsp, ipwhere, sizeof(ipwhere));
        g_run_ended = 1;
        report_hot_imports((unsigned)g_imports_seen);
        report_hot_sites();
        if (import_ring_on()) {
            unsigned n = g_ring_count < P2_IMPORT_RING ? g_ring_count : P2_IMPORT_RING;
            p2_ring_entry mine[24];
            unsigned take = 0;
            for (unsigned k = n; k > 0 && take < 24; k--) {
                unsigned idx = (g_ring_count - k) % P2_IMPORT_RING;
                if (g_main_tid && g_ring[idx].tid != g_main_tid)
                    continue;
                mine[take++] = g_ring[idx];
            }
            write_str("       main thread's last imports (oldest first):");
            for (unsigned k = 0; k < take; k++) {
                char entry_line[128];
                snprintf(entry_line, sizeof(entry_line), "\n         %.19s#%llx <- guest 0x%llx",
                         mine[take - 1 - k].lib, mine[take - 1 - k].nid, mine[take - 1 - k].caller);
                write_str(entry_line);
            }
            write_str("\n");
        }
        {
            /* The two paths this pass built, reported as they behaved: how many
             * event-queue waits ran and how many a completion woke, and how many
             * flips the guest submitted versus how many frames were written out. */
            unsigned long eq_waits = 0, eq_wakes = 0, vo_flips = 0, vo_dumps = 0;
            p2_equeue_stats(&eq_waits, &eq_wakes);
            p2_vo_stats(&vo_flips, &vo_dumps);
            const unsigned long vo_translated = p2_vo_translated_presents();
            unsigned long dcb_done = 0, dcb_packets = 0, dcb_draws = 0, dcb_missed = 0;
            p2_gnm_stats(&dcb_done, &dcb_packets, &dcb_draws, &dcb_missed);
            p2_dump_tables();
            p2_peek();
            p2_scan_vtables();
            p2_kernel_sync_report();
            p2_kernel_thread_report();
            /* The stream issuer's object as it stands when the run stops, so "no
             * request is outstanding" is read from the object, not inferred. */
            if (g_issuer_obj)
                issuer_dump(g_issuer_obj, "at the timeout report");
            else if (issuer_enabled())
                write_str("[issuer] the probe was armed but no read was issued through it\n");
            double first_flip = p2_vo_first_flip_ms();
            double last = trace_now_ms();
            char eq_line[420];
            snprintf(eq_line, sizeof(eq_line),
                     "       event queues: %lu wait(s), %lu woken by a completion; video out: "
                     "%lu flip(s) presented (%lu from the translated target), %lu frame(s) written out\n"
                     "       gnm: %lu command buffer(s) decoded (%lu packet(s), %lu draw(s)), "
                     "%lu not resolvable to guest memory\n"
                     "       flips: %.1f/s over the presenting span\n",
                     eq_waits, eq_wakes, vo_flips, vo_translated, vo_dumps, dcb_done, dcb_packets, dcb_draws,
                     dcb_missed,
                     (vo_flips && last > first_flip) ? (double)vo_flips / ((last - first_flip) / 1000.0)
                                                     : 0.0);
            write_str(eq_line);
            /* `P2_TEX_PROV` armed: whether any draw of the run rendered into the word it names. */
            p2_gnm_texprov_report();
            /* `P2_COMPOSE_END=<n>` armed: the last textured draws, with their own T# and UV rect. */
            p2_gnm_compose_end_report();
            {
                /* The longest gap between two presented flips: the frame path's own stall, measured
                 * at the present, so a decode or a copy inside one frame cannot hide from it. */
                unsigned long at = 0;
                const double gap = p2_vo_longest_flip_gap_ms(&at);
                double tops[3] = {0.0, 0.0, 0.0};
                unsigned long top_at[3] = {0, 0, 0};
                const unsigned ntops = p2_vo_top_flip_gaps(tops, top_at, 3u);
                char gap_line[384];
                int n = snprintf(gap_line, sizeof(gap_line),
                                 "       longest flip interval: %.1f ms (flip %lu ended it); 16.7 ms "
                                 "is 60 fps, 20.0 ms is 50 fps\n",
                                 gap, at);
                n += snprintf(gap_line + n, sizeof(gap_line) - (size_t)n, "       the three longest: ");
                for (unsigned k = 0; k < ntops && n > 0 && (size_t)n < sizeof(gap_line); k++)
                    n += snprintf(gap_line + n, sizeof(gap_line) - (size_t)n, "%s%.1f ms (flip %lu)",
                                  k ? ", " : "", tops[k], top_at[k]);
                snprintf(gap_line + n, sizeof(gap_line) - (size_t)n, "\n");
                write_str(gap_line);
                /* The title phase's own rate: the median of the newest intervals, so the
                 * presenting-span average (dominated by the loading phase) is not the only figure
                 * a frame-cost change is judged on (2026-12-14 (og)). */
                double rec[16];
                const unsigned nrec = p2_vo_recent_flip_gaps(rec, 16u);
                if (nrec >= 3u) {
                    double srt[16];
                    memcpy(srt, rec, nrec * sizeof *srt);
                    for (unsigned x = 1; x < nrec; x++)
                        for (unsigned y = x; y > 0u && srt[y - 1u] > srt[y]; y--) {
                            const double t = srt[y];
                            srt[y] = srt[y - 1u];
                            srt[y - 1u] = t;
                        }
                    const double med = (nrec & 1u) ? srt[nrec / 2u]
                                                   : 0.5 * (srt[nrec / 2u - 1u] + srt[nrec / 2u]);
                    char rate_line[192];
                    snprintf(rate_line, sizeof(rate_line),
                             "       the last %u flips: median %.1f ms (%.2f flips/s) - the title "
                             "phase's own rate\n",
                             nrec, med, med > 0.0 ? 1000.0 / med : 0.0);
                    write_str(rate_line);
                }
            }
            {
                /* The same question from the guest's side: how long its worst submission waited in
                 * this runtime. A decode on this thread is here at its full size; the same decode on
                 * a worker thread is not. */
                unsigned long seq = 0;
                struct p2_gnm_submission subs[3];
                memset(subs, 0, sizeof(subs));
                const unsigned nret = p2_gnm_top_submissions(subs, 3u);
                char retire_line[320];
                int m = snprintf(retire_line, sizeof(retire_line),
                                 "       longest submission: %.1f ms (submission %lu: %.1f ms "
                                 "decode, %.1f compose, %.1f atlas, %lu draw(s); %.1f ms of "
                                 "it on this thread's CPU, so %.1f ms was descheduled); the frame "
                                 "budget is 16.7 ms at 60 fps; the three longest: ",
                                 p2_gnm_longest_retire_ms(&seq), seq, subs[0].decode_ms,
                                 subs[0].compose_ms, subs[0].atlas_ms, subs[0].draws, subs[0].cpu_ms,
                                 subs[0].ms - subs[0].cpu_ms);
                for (unsigned k = 0; k < nret && m > 0 && (size_t)m < sizeof(retire_line); k++)
                    m += snprintf(retire_line + m, sizeof(retire_line) - (size_t)m,
                                  "%s%.1f ms (#%lu: %.1f decode / %.1f compose)", k ? ", " : "",
                                  subs[k].ms, subs[k].seq, subs[k].decode_ms, subs[k].compose_ms);
                snprintf(retire_line + m, sizeof(retire_line) - (size_t)m, "\n");
                write_str(retire_line);
            }
            {
                /* What the guest's command buffers are made of, across the whole run. */
                unsigned ops[12];
                unsigned long counts[12];
                unsigned n = p2_gnm_opcodes(ops, counts, 12);
                char op_line[512];
                int used = snprintf(op_line, sizeof(op_line), "       gnm opcodes:");
                for (unsigned i = 0; i < n && i < 12; i++)
                    used += snprintf(op_line + used, sizeof(op_line) - (size_t)used,
                                     " %s(0x%02x) x %lu", p2_gnm_opcode_name(ops[i]), ops[i],
                                     counts[i]);
                snprintf(op_line + used, sizeof(op_line) - (size_t)used, "\n");
                write_str(op_line);
            }
        }
        report_hle_stats();
        report_import_tails();
        if (g_ip_stats_on)
            p2_import_stats_dump();
        p2_audio_out_shutdown();
        p2_pad_summary();
        write_str("       all threads now:\n");
        sample_all_threads();
        /* The harness ends the run here. Returning from the handler let main
         * tear down while guest threads were still running, and one of them then
         * faulted at 0x308 on memory that had just been unmapped — a crash that
         * belongs to the shutdown, not to the guest's path (2026-12-05). */
        _exit(0);
        write_str("\n");
        _exit(0);
    }

    p2_guest_label(g_image, ip, ipwhere, sizeof(ipwhere));
    p2_guest_label(g_image, (uint64_t)si->si_addr, where, sizeof(where));
    const char *how = si->si_code == SEGV_MAPERR   ? "unmapped"
                      : si->si_code == SEGV_ACCERR ? "permission denied"
                      : si->si_code == SEGV_BNDERR ? "bounds"
                                                   : "fault";
    snprintf(line, sizeof(line),
             "\n[boot] %s: address 0x%llx (%s, %s)\n"
             "       rip 0x%llx (%s) %s+0x%llx\n"
             "       rsp 0x%llx rbp 0x%llx\n"
             "       fs 0x%llx (host slot %s, %u of %d slots used)\n"
             "       before this: %d import call(s), %d trapped syscall(s)\n",
             sig_name, (unsigned long long)si->si_addr, where, how, ip, ipwhere,
             fault_sym_name, fault_sym_off, rsp, rbp,
             (unsigned long long)host, host_fs_base() ? "present" : "MISSING",
             host_fs_slots_used(), P2_HOST_FS_SLOTS, g_imports_seen, g_syscalls_seen);
    write_str(line);
    snprintf(line, sizeof(line),
             "       where: p2_import_call at 0x%llx, difference from rip 0x%llx\n",
             (unsigned long long)(uintptr_t)&p2_import_call,
             (unsigned long long)((int64_t)ip - (int64_t)(uintptr_t)&p2_import_call));
    write_str(line);

#if defined(__x86_64__)
    greg_t *g = uc->uc_mcontext.gregs;
    snprintf(line, sizeof(line),
             "       rax 0x%llx rbx 0x%llx rcx 0x%llx rdx 0x%llx\n"
             "       rsi 0x%llx rdi 0x%llx r8  0x%llx r9  0x%llx\n"
             "       r10 0x%llx r11 0x%llx r12 0x%llx r13 0x%llx r14 0x%llx r15 0x%llx\n",
             (unsigned long long)g[REG_RAX], (unsigned long long)g[REG_RBX],
             (unsigned long long)g[REG_RCX], (unsigned long long)g[REG_RDX],
             (unsigned long long)g[REG_RSI], (unsigned long long)g[REG_RDI],
             (unsigned long long)g[REG_R8], (unsigned long long)g[REG_R9],
             (unsigned long long)g[REG_R10], (unsigned long long)g[REG_R11],
             (unsigned long long)g[REG_R12], (unsigned long long)g[REG_R13],
             (unsigned long long)g[REG_R14], (unsigned long long)g[REG_R15]);
    write_str(line);

    report_backtrace(rbp, rsp, ipwhere, sizeof(ipwhere));
#endif

    /* Gated: the object graph at the fault. The renderer's first device update dies
     * reading [[rdi+0x88]+0x68], so name both objects and that field rather than
     * guessing from the instruction alone. */
    {
        const char *on = getenv("P2_TRIE_DBG");
        if (!on)
            on = getenv("P2_WATCH_ALLOC");
        if (!on)
            on = getenv("P2_FREED_LOG");
#if defined(__x86_64__)
        if (on && *on && *on != '0' && g_image && ip >= (uint64_t)(uintptr_t)g_image->base &&
            ip < (uint64_t)(uintptr_t)g_image->base + g_image->span) {
            uint64_t rdi = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
            if (p2_hle_guest_pointer(rdi, 0x100)) {
                uint64_t vt = *(const uint64_t *)(uintptr_t)rdi;
                uint64_t inner = *(const uint64_t *)(uintptr_t)(rdi + 0x88);
                snprintf(line, sizeof(line), "[gate] fault obj 0x%llx vtable 0x%llx inner 0x%llx\n",
                         (unsigned long long)rdi, (unsigned long long)vt,
                         (unsigned long long)inner);
                write_str(line);
                {
                    unsigned long long fsz = 0, asite = 0, fsite = 0, fblk = 0;
                    extern int p2_heap_freed_record(uintptr_t p, unsigned long long *size,
                                                    unsigned long long *alloc_site,
                                                    unsigned long long *free_site,
                                                    unsigned long long *block);
                    extern int p2_heap_alloc_record(uintptr_t p, unsigned long long *size,
                                                    unsigned long long *site,
                                                    unsigned long long *block);
                    unsigned long long lsz = 0, lsite = 0, lblk = 0;
                    if (p2_heap_alloc_record((uintptr_t)inner, &lsz, &lsite, &lblk)) {
                        snprintf(line, sizeof(line),
                                 "[gate]   inner 0x%llx = block 0x%llx + 0x%llx, size 0x%llx, alloc 0x%llx\n",
                                 (unsigned long long)inner, lblk,
                                 (unsigned long long)((uintptr_t)inner - lblk), lsz, lsite);
                        write_str(line);
                        uint64_t b0 = 0, b8 = 0, b68 = 0, b70 = 0, bvt = 0;
                        memcpy(&bvt, (void *)(uintptr_t)lblk, 8);
                        memcpy(&b8, (void *)(uintptr_t)(lblk + 8), 8);
                        memcpy(&b0, (void *)(uintptr_t)(lblk + 0x18), 8);
                        memcpy(&b68, (void *)(uintptr_t)(lblk + 0x68), 8);
                        memcpy(&b70, (void *)(uintptr_t)(lblk + 0x70), 8);
                        snprintf(line, sizeof(line),
                                 "[gate]   block raw vt=0x%llx +08=0x%llx +18=0x%llx +68=0x%llx +70=0x%llx\n",
                                 (unsigned long long)bvt, (unsigned long long)b8,
                                 (unsigned long long)b0, (unsigned long long)b68,
                                 (unsigned long long)b70);
                        write_str(line);
                    }
                    extern int p2_heap_watch_report(uintptr_t p, unsigned *frees,
                                                    unsigned long long *free_site);
                    unsigned wfrees = 0;
                    unsigned long long wsite = 0;
                    if (p2_heap_watch_report((uintptr_t)inner, &wfrees, &wsite)) {
                        uint64_t w0 = 0, w60 = 0, w68 = 0, w70 = 0;
                        memcpy(&w0, (void *)(uintptr_t)inner, 8);
                        memcpy(&w60, (void *)(uintptr_t)(inner + 0x60), 8);
                        memcpy(&w68, (void *)(uintptr_t)(inner + 0x68), 8);
                        memcpy(&w70, (void *)(uintptr_t)(inner + 0x70), 8);
                        snprintf(line, sizeof(line),
                                 "[gate]   inner raw +00=0x%llx +60=0x%llx +68=0x%llx +70=0x%llx\n",
                                 (unsigned long long)w0, (unsigned long long)w60,
                                 (unsigned long long)w68, (unsigned long long)w70);
                        write_str(line);
                        snprintf(line, sizeof(line), "[gate]   inner block watched: %u free(s), first by 0x%llx\n",
                                 wfrees, wsite);
                        write_str(line);
                    }
                    if (p2_heap_freed_record((uintptr_t)inner, &fsz, &asite, &fsite, &fblk)) {
                        snprintf(line, sizeof(line),
                                 "[gate]   inner block 0x%llx size 0x%llx alloc 0x%llx free 0x%llx\n",
                                 fblk, fsz, asite, fsite);
                        write_str(line);
                    }
                }
                {
                    unsigned long long fsz = 0, fsite = 0, fblk = 0;
                    extern int p2_heap_freed_describe(uintptr_t p, unsigned long long *size,
                                                      unsigned long long *site,
                                                      unsigned long long *block);
                    if (p2_heap_freed_describe((uintptr_t)inner, &fsz, &fsite, &fblk)) {
                        snprintf(line, sizeof(line),
                                 "[gate]   inner block 0x%llx was FREED (size 0x%llx) by guest 0x%llx\n",
                                 fblk, fsz, fsite);
                        write_str(line);
                    }
                }
                {
                    /* The key the lookup compares is a std::string object at 0xc1f248, not a
                     * C string: data pointer at +0, size at +8, inline bytes at +0x10 when the
                     * size is below 16. Printing its bytes as chars produced garbage once. */
                    if (g_image && p2_hle_guest_pointer((uint64_t)(uintptr_t)g_image->base + 0xc1f248, 64)) {
                        uint64_t kbase = (uint64_t)(uintptr_t)g_image->base + 0xc1f248;
                        uint64_t kptr = *(const uint64_t *)(uintptr_t)kbase;
                        uint64_t ksize = *(const uint64_t *)(uintptr_t)(kbase + 8);
                        const char *kdata = (const char *)(uintptr_t)(ksize < 16 ? kbase + 0x10 : kptr);
                        snprintf(line, sizeof(line),
                                 "[gate]   lookup key size %llu data 0x%llx \"%.40s\"\n",
                                 (unsigned long long)ksize, (unsigned long long)kptr,
                                 (kdata && p2_hle_guest_pointer((uint64_t)(uintptr_t)kdata, 1)) ? kdata : "");
                        write_str(line);
                        snprintf(line,
                                 sizeof(line),
                                 "[gate]   inner raw +00=0x%llx +08=0x%llx +60=0x%llx +68=0x%llx\n",
                                 (unsigned long long)(p2_hle_guest_pointer(inner, 0x70)
                                                          ? *(const uint64_t *)(uintptr_t)inner
                                                          : 0),
                                 (unsigned long long)(p2_hle_guest_pointer(inner, 0x70)
                                                          ? *(const uint64_t *)(uintptr_t)(inner + 8)
                                                          : 0),
                                 (unsigned long long)(p2_hle_guest_pointer(inner, 0x70)
                                                          ? *(const uint64_t *)(uintptr_t)(inner + 0x60)
                                                          : 0),
                                 (unsigned long long)(p2_hle_guest_pointer(inner, 0x70)
                                                          ? *(const uint64_t *)(uintptr_t)(inner + 0x68)
                                                          : 0));
                        write_str(line);
                    }
                }
                if (p2_hle_guest_pointer(vt, 0x80)) {
                    const uint64_t *v = (const uint64_t *)(uintptr_t)vt;
                    snprintf(line, sizeof(line), "[gate]   obj vtable:");
                    write_str(line);
                    for (int k = 0; k < 12; k++) {
                        snprintf(line, sizeof(line), " +%#04x=0x%llx", k * 8,
                                 (unsigned long long)v[k]);
                        write_str(line);
                    }
                    write_str("\n");
                }
                if (p2_hle_guest_pointer(inner, 0x100)) {
                    const uint64_t *o = (const uint64_t *)(uintptr_t)inner;
                    snprintf(line, sizeof(line),
                             "[gate]   inner vtable 0x%llx +60 0x%llx +68 0x%llx +70 0x%llx "
                             "+78 0x%llx\n",
                             (unsigned long long)o[0], (unsigned long long)o[0x60 / 8],
                             (unsigned long long)o[0x68 / 8], (unsigned long long)o[0x70 / 8],
                             (unsigned long long)o[0x78 / 8]);
                    write_str(line);
                }
            }
        }
#endif
    }

    /* An unimplemented import answers 0. When the fault address is 0, say so:
     * the loader state is not the suspect, the HLE answer is. */
    if (import_ring_on()) {
        unsigned n = g_ring_count < P2_IMPORT_RING ? g_ring_count : P2_IMPORT_RING;
        unsigned take = n < 48 ? n : 48;
        write_str("       recent imports (oldest first):");
        for (unsigned k = 0; k < take; k++) {
            unsigned idx = (g_ring_count - take + k) % P2_IMPORT_RING;
            snprintf(line, sizeof(line), "\n         %s#%llx <- guest 0x%llx", g_ring[idx].lib,
                     g_ring[idx].nid, g_ring[idx].caller);
            write_str(line);
        }
        write_str("\n");
    }
    const char *act = p2_guest_active_import();
    if (act[0]) {
        snprintf(line, sizeof(line), "       call: %s\n", act);
        write_str(line);
    }
    if (g_last_import_index >= 0 && (uint64_t)si->si_addr < 0x10000) {
        snprintf(line, sizeof(line),
                 "       note: the last import call (#%d, %s %s NID 0x%016llx, from guest 0x%llx) "
                 "returned 0x%llx, and this fault reads 0x%llx — the value comes from the HLE "
                 "answer, not from the loaded image\n",
                 g_last_import_index, g_last_lib, g_last_exp_name,
                 (unsigned long long)g_last_nid, (unsigned long long)g_last_import_caller,
                 (unsigned long long)g_last_import_returned, (unsigned long long)si->si_addr);
        write_str(line);
    }
    report_hle_stats();
    p2_audio_out_shutdown();
        p2_pad_summary();

    fs_set(host);
    _exit(128 + sig);
}

/* The game's libc issues Orbis syscalls directly. Under a PC kernel the numbers
 * mean something else entirely, so every syscall is trapped (SECCOMP_RET_TRAP)
 * and answered with ENOSYS. That both keeps the port from performing random
 * host operations and produces the list of calls the runtime has to provide. */
/* P2_NO_STACK_PROTECTOR: a signal handler is entered with whatever FS the
 * interrupted code had, and it restores the host's base partway through, so a
 * canary read in the prologue would be compared against a different FS base in
 * the epilogue (measured 2026-12-06 (dl): a SIGABRT arriving from guest code made
 * this handler's own canary "fail" and turned every report into exit 134). */
P2_NO_STACK_PROTECTOR static void syscall_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    ucontext_t *uc = (ucontext_t *)ctx;
#if defined(__x86_64__)
    uint64_t guest_fs = fs_get();
    restore_host_fs();

    unsigned long long nr = (unsigned long long)si->si_syscall;
    greg_t *g = uc->uc_mcontext.gregs;
    unsigned long long a1 = (unsigned long long)g[REG_RDI];
    unsigned long long a2 = (unsigned long long)g[REG_RSI];
    unsigned long long a3 = (unsigned long long)g[REG_RDX];
    char line[256];

    g_syscalls_seen++;
    if (g_syscall_log_budget > 0) {
        g_syscall_log_budget--;
        char where[128];
        p2_guest_label(g_image, (uint64_t)g[REG_RIP], where, sizeof(where));
        snprintf(line, sizeof(line), "[boot] syscall %llu(0x%llx, 0x%llx, 0x%llx) from %s -> ENOSYS\n",
                 nr, a1, a2, a3, where);
        write_str(line);
    } else if (g_syscalls_seen == 49) {
        write_str("[boot] (further syscalls not logged)\n");
    }

    /* Report ENOSYS and step over the two-byte `syscall` instruction. */
    unsigned char *ip = (unsigned char *)(uintptr_t)g[REG_RIP];
    g[REG_RAX] = (greg_t)(-38);
    if (ip[0] == 0x0f && ip[1] == 0x05)
        g[REG_RIP] += 2;

    fs_set(guest_fs);
#else
    (void)si;
    (void)uc;
#endif
}

#if defined(__linux__)
/* Only a syscall instruction executed from *guest code* is trapped. The filter
 * decides on the trapping instruction pointer: the guest image lives at a known
 * host range, so a syscall from the harness itself (its own libc: mmap, futex,
 * clock_gettime, ...) is allowed through. Filtering on the syscall number alone
 * would also catch the runtime's libc, and answering ENOSYS to its own mmap
 * makes the heap fail and glibc abort — measured, not hypothetical. */
static int install_syscall_trap(const p2_image *img)
{
    uint64_t base = (uint64_t)(uintptr_t)img->base;
    uint64_t end = base + img->span;
    if (!base || base + img->span > 0xffffffffull)
        return -1; /* the 32-bit compare below would be wrong; do not trap */

    struct sock_filter filter[] = {
        /* A = high 32 bits of the trapping instruction pointer. */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 (uint32_t)(offsetof(struct seccomp_data, instruction_pointer) + 4)),
        /* Not in the low 4 GiB: the harness or its libc, never the image. */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 4),
        /* A = low 32 bits, then offset inside the image. */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer)),
        BPF_STMT(BPF_ALU | BPF_SUB | BPF_K, (uint32_t)base),
        /* Offset >= span: past the image, so not guest code. */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)img->span, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    (void)end;
    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
        .filter = filter,
    };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
        return -1;
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
}
#endif

static int install_handlers(char *err, size_t err_len)
{
    static char altstack[64 * 1024]; /* SIGSTKSZ is not a constant on glibc */
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    if (sigaltstack(&ss, NULL) != 0) {
        snprintf(err, err_len, "sigaltstack: %s", strerror(errno));
        return -1;
    }

    /* The all-thread sample: the timeout signal lands on whichever thread the
     * kernel picks, which is usually not the one that stopped making progress
     * (2026-12-05: the report kept naming the idle callback pump). Each thread
     * answers this one with its own rip and rsp. */
    struct sigaction sample;
    memset(&sample, 0, sizeof(sample));
    sample.sa_sigaction = thread_sample_handler;
    sample.sa_flags = SA_SIGINFO;
    sigemptyset(&sample.sa_mask);
    sigaction(SIGURG, &sample, NULL);

    /* The thread that runs the guest entry point, so the import ring can report its
     * own tail instead of the worker threads' wait calls. */
    g_main_tid = (long)syscall(SYS_gettid);
    /* Gated: if the harness was asked to watch a guest address for writes, arm it now,
     * before the guest runs. P2_WATCH_PAGE_GUEST=<hex guest address>. */
    {
        const char *w = getenv("P2_WATCH_PAGE_GUEST");
        if (w && *w) {
            uintptr_t guest = (uintptr_t)strtoull(w, NULL, 16);
            if (guest)
                p2_watch_write_page(guest);
        }
    }
    struct sigaction ab;
    memset(&ab, 0, sizeof(ab));
    ab.sa_sigaction = abort_report;
    ab.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGABRT, &ab, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    const int faults[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGALRM};
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
        sigaction(faults[i], &sa, NULL);

    struct sigaction sys_sa;
    memset(&sys_sa, 0, sizeof(sys_sa));
    sys_sa.sa_sigaction = syscall_handler;
    sys_sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sys_sa.sa_mask);
    if (sigaction(SIGSYS, &sys_sa, NULL) != 0) {
        snprintf(err, err_len, "sigaction(SIGSYS): %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* The reference loader (bbport, scripts/prepare.py) does not trust p_offset:
 * each SELF entry carries the index of the program header it belongs to in the
 * top bits of its properties word, entry `index` = (props >> 20) & 0xfff, and a
 * data-bearing entry must carry exactly that header's file size. That rule gives
 * the container offset of every segment, including the dynlib data, without
 * guessing. */
typedef struct {
    uint64_t base;   /* container offset of guest 0 */
    uint64_t dynlib; /* container offset of the dynlib data segment */
    uint64_t dynlib_size;
} p2_container;

/* Container offset of one program header's content, from the SELF entry table.
 *
 * A SELF entry names the program header it belongs to (index in the properties
 * word) and carries its own offset and file size, so the container is not
 * obliged to store the segments at a fixed distance from guest address 0. Peggle
 * 2's eboot does not: PT_LOAD 0 sits at 0x67f0 (= guest 0 + 0x67f0, which is why
 * the base rule looked right) but the read-write segment sits at 0xc093b0, 0x1440
 * bytes *before* guest 0xc04000 + 0x67f0. Loading it at the derived offset put
 * every game global 0x1440 bytes off: the boot read a float table where a cached
 * handle belonged and used 0x3efb3b99 as an index (2026-12-04).
 *
 * Returns 1 and the offset when the entry table covers this header, 0 otherwise. */
static int segment_container_offset(const p2_self_info *self, const p2_elf_info *elf, unsigned index,
                                    uint64_t *at)
{
    if (!self->is_self)
        return 0;
    for (uint16_t i = 0; i < self->entry_count; i++) {
        uint64_t props = self->entries[i].id; /* low word of the entry's properties */
        unsigned which = (unsigned)((props >> 20) & 0xfffu);
        if ((props & 0x800u) == 0 || which != index || which >= elf->ph_count)
            continue; /* metadata block, or a different program header */
        if (self->entries[i].file_size != elf->segments[index].file_size)
            continue; /* the entry does not describe this header's bytes */
        *at = self->entries[i].offset;
        return 1;
    }
    return 0;
}

static int derive_container(const p2_self_info *self, const p2_elf_info *elf, p2_container *out,
                            const char **how)
{
    static const char *kDerived = "SELF entry table (reference loader rule)";
    out->base = 0;
    out->dynlib = 0;
    out->dynlib_size = 0;
    int have_base = 0;

    for (uint16_t i = 0; i < self->entry_count; i++) {
        uint64_t props = self->entries[i].id; /* low word of the entry's properties */
        unsigned index = (unsigned)((props >> 20) & 0xfffu);
        int has_data = (props & 0x800u) != 0;
        if (!has_data || index >= elf->ph_count)
            continue; /* metadata block, not segment content */
        const p2_segment *seg = &elf->segments[index];
        if (self->entries[i].file_size != seg->file_size)
            continue;
        if (seg->type == P2_PT_LOAD && seg->vaddr == 0) {
            out->base = self->entries[i].offset;
            have_base = 1;
        } else if (seg->type == 0x61000000u /* PT_SCE_DYNLIBDATA */) {
            out->dynlib = self->entries[i].offset;
            out->dynlib_size = self->entries[i].file_size;
        }
    }
    if (!have_base)
        return -1;
    *how = kDerived;
    return 0;
}

/* Guest main thread stack: the reference loader gives the entry a fresh 8 MiB
 * stack at a low address, not the host stack, because the guest's own frames and
 * its frame pointer chain have to live in guest-reachable memory. */
_Static_assert(P2_FS_PAIRS == P2_TCB_POOL_COUNT + 1,
               "the FS pair table must have one slot per TCB the pool can hand out");
static uint64_t g_tcb_pool_base;
static unsigned g_tcb_pool_used;
static uint64_t g_stack_guard;

static int alloc_guest_stack(p2_image *img, char *err, size_t err_len)
{
    const uint64_t at = 0x20000000ull; /* 512 MiB: low, empty, below the image bias */
    const size_t size = 8u << 20;
    void *got = mmap((void *)(uintptr_t)at, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
    if (got == MAP_FAILED || (uintptr_t)got != at) {
        snprintf(err, err_len, "cannot map the guest stack at 0x%llx: %s", (unsigned long long)at,
                 strerror(errno));
        return -1;
    }
    img->stack = got;
    img->stack_size = size;

    /* A TCB for the guest's FS base: self pointer at fs:0, rest zeroed. The
     * runtime fills in the real Orbis fields as they get implemented. */
    /* The TCB keeps P2_TCB_PAD bytes of the stack mapping to itself: the guest's
     * stack top is that far below the TCB, so glibc's negative-offset TLS block
     * (written whenever host code runs with the guest TCB in FS) lands in this pad
     * instead of in a guest frame. */
    const uint64_t tcb_at = at + size;
    void *tcb = mmap((void *)(uintptr_t)tcb_at, P2_TCB_PAGE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (tcb == MAP_FAILED || (uintptr_t)tcb != tcb_at) {
        snprintf(err, err_len, "cannot map the guest TCB at 0x%llx: %s", (unsigned long long)tcb_at,
                 strerror(errno));
        return -1;
    }
    *(uint64_t *)tcb = tcb_at; /* fs:0 points at the TCB itself */
    img->tcb = tcb;

    /* A pool of TCBs for the threads the guest creates. PS4 threads each own a
     * TCB (fs:) with their own TLS, canary at +0x28 and stack bookkeeping; sharing
     * the main one let one worker clobber another's canary and made two runs
     * disagree (2026-12-05). The slots are mapped up front so a thread can be
     * started at any point without a mapping call inside the HLE. */
    /* Each slot is its own TLS pad followed by its TCB, so slot n's TCB is
     * tcb_at + (n + 1) * P2_TCB_STRIDE and the FS-pair index stays a division. */
    const uint64_t pool_at = tcb_at + P2_TCB_PAGE;
    void *pool = mmap((void *)(uintptr_t)pool_at, P2_TCB_POOL_COUNT * P2_TCB_STRIDE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
    if (pool == MAP_FAILED || (uintptr_t)pool != pool_at) {
        snprintf(err, err_len, "cannot map the guest TCB pool at 0x%llx: %s",
                 (unsigned long long)pool_at, strerror(errno));
        return -1;
    }
    g_tcb_pool_base = pool_at;
    g_tcb_first = tcb_at;
    g_tcb_pool_used = 0;
    return 0;
}

/* A fresh guest TCB for a thread: self pointer at fs:0 and the guard at fs:0x28,
 * which is what the guest's own CRT did for the main thread. */
uint64_t p2_guest_tcb_alloc(void)
{
    if (!g_tcb_pool_base || g_tcb_pool_used >= P2_TCB_POOL_COUNT)
        return 0;
    uint64_t at = g_tcb_pool_base + (uint64_t)(g_tcb_pool_used++) * P2_TCB_STRIDE +
                  (P2_TCB_STRIDE - P2_TCB_PAGE);
    memset((void *)(uintptr_t)(at - P2_TCB_PAD), 0, P2_TCB_PAD + P2_TCB_PAGE);
    *(uint64_t *)(uintptr_t)at = at; /* fs:0 points at the TCB itself */
    if (g_stack_guard)
        *(uint64_t *)(uintptr_t)(at + 0x28) = g_stack_guard;
    return at;
}

uint64_t p2_guest_tcb_pool_end(void)
{
    return g_tcb_pool_base ? g_tcb_pool_base + (uint64_t)P2_TCB_POOL_COUNT * P2_TCB_STRIDE : 0;
}

int p2_image_map(const char *game_dir, uint64_t layout_base, p2_image *img, char *err, size_t err_len)
{
    char path[P2_PATH_MAX];
    p2_runtime rt;

    if (!img) {
        snprintf(err, err_len, "no image");
        return -1;
    }
    memset(img, 0, sizeof(*img));

    if (p2_runtime_init(&rt, game_dir) != 0) {
        snprintf(err, err_len, "%s is not a game folder", game_dir);
        return -1;
    }
    p2_runtime_set_global(&rt); /* the HLE modules resolve /app0 through this */
    if (!p2_runtime_resolve(&rt, "/app0/eboot.bin", path, sizeof(path))) {
        snprintf(err, err_len, "cannot map /app0/eboot.bin");
        return -1;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, err_len, "cannot open %s", path);
        return -1;
    }
    p2_self_info self;
    if (p2_self_read(f, &self, err, err_len) != 0) {
        fclose(f);
        return -1;
    }
    if (p2_elf_read(f, self.elf_offset, &img->elf, err, err_len) != 0) {
        fclose(f);
        return -1;
    }
    if (img->elf.machine != 0x3e) {
        snprintf(err, err_len, "not an x86-64 executable");
        fclose(f);
        return -1;
    }
    img->entry = img->elf.entry;

    uint64_t end = 0;
    for (uint16_t i = 0; i < img->elf.ph_count; i++) {
        const p2_segment *seg = &img->elf.segments[i];
        if (seg->type == P2_PT_LOAD && seg->vaddr + seg->mem_size > end)
            end = seg->vaddr + seg->mem_size;
    }
    img->span = (size_t)((end + 0xfff) & ~(uint64_t)0xfff);

    p2_container container;
    img->layout = "ELF layout (p_offset is a file offset)";
    if (layout_base != P2_LAYOUT_DERIVED) {
        container.base = layout_base;
        container.dynlib = 0;
        container.dynlib_size = 0;
        img->layout = "forced on the command line";
    } else if (self.is_self) {
        if (derive_container(&self, &img->elf, &container, &img->layout) != 0) {
            snprintf(err, err_len, "cannot derive the container layout: no SELF entry indexes PT_LOAD 0");
            fclose(f);
            return -1;
        }
    } else {
        container.base = 0;
        container.dynlib = 0;
        container.dynlib_size = 0;
    }
    img->image_base = container.base;

    /* The guest's image starts at guest 0 and owns it, so it is loaded at a bias
     * and relocated; see P2_GUEST_BIAS. */
    void *want = (void *)(uintptr_t)P2_GUEST_BIAS;
    void *got = mmap(want, img->span, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == MAP_FAILED || got != want) {
        snprintf(err, err_len, "cannot map guest memory at 0x%llx..0x%llx: %s",
                 (unsigned long long)P2_GUEST_BIAS, (unsigned long long)(P2_GUEST_BIAS + img->span),
                 strerror(errno));
        fclose(f);
        return -1;
    }
    img->base = (uint8_t *)got;
    img->mapped_low = 0; /* guest 0 is mapped (at a bias) */

    unsigned placed_by_entry = 0, placed_by_base = 0;
    for (uint16_t i = 0; i < img->elf.ph_count; i++) {
        const p2_segment *seg = &img->elf.segments[i];
        if (seg->type != P2_PT_LOAD || seg->file_size == 0)
            continue;
        uint64_t src = container.base + seg->vaddr;
        uint64_t from_entry;
        if (segment_container_offset(&self, &img->elf, i, &from_entry)) {
            src = from_entry;
            placed_by_entry++;
        } else {
            placed_by_base++;
        }
        if (src >= self.file_len)
            continue; /* nothing in the file: a .bss-style tail */
        uint64_t want_n = seg->file_size;
        if (src + want_n > self.file_len)
            want_n = self.file_len - src;
        if (want_n == 0)
            continue;
        if (fseek(f, (long)src, SEEK_SET) != 0 ||
            fread(host_of(img, seg->vaddr), 1, (size_t)want_n, f) != (size_t)want_n) {
            snprintf(err, err_len, "cannot read segment %u", (unsigned)i);
            fclose(f);
            return -1;
        }
    }

    {
        char line[160];
        snprintf(line, sizeof(line),
                 "[boot] segments placed by SELF entry table: %u, by the guest+0x%llx base rule: %u\n",
                 placed_by_entry, (unsigned long long)container.base, placed_by_base);
        write_str(line);
    }

    if (container.dynlib && container.dynlib_size) {
        if (p2_dynlib_read(f, container.dynlib, container.dynlib_size, &img->dynlib, err, err_len) == 0) {
            img->has_dynlib = 1;
            img->relocs = p2_dynlib_apply_rela(&img->dynlib, img->base, img->span);
            /* P2_RELA_REF=<hex> names the slots that hold a given code address: a function with no
             * `call` is reached through a pointer written by a relocation, and this prints the slot
             * so its owner can be read. */
            if (getenv("P2_RELA_DUMP")) {
                const p2_dynlib *d = &img->dynlib;
                unsigned shown = 0;
                for (uint64_t o = 0; d->rela && o + d->relaent <= d->relasz && shown < 5;
                     o += d->relaent) {
                    uint64_t at = d->rela + o;
                    if (at + 24 > d->size)
                        break;
                    const uint8_t *r = d->data + at;
                    uint64_t ro = 0, ri = 0, ra = 0;
                    memcpy(&ro, r, 8);
                    memcpy(&ri, r + 8, 8);
                    memcpy(&ra, r + 16, 8);
                    fprintf(stderr, "[rela] raw off 0x%llx type %u addend 0x%llx\n",
                            (unsigned long long)ro, (unsigned)(ri & 0xffffffffu),
                            (unsigned long long)ra);
                    shown++;
                }
                fprintf(stderr, "[rela] relasz 0x%llx relaent 0x%llx image_base 0x%llx base 0x%llx\n",
                        (unsigned long long)d->relasz, (unsigned long long)d->relaent,
                        (unsigned long long)img->image_base,
                        (unsigned long long)(uintptr_t)img->base);
            }
            fprintf(stderr,
                    "[init] DT_INIT 0x%llx DT_INIT_ARRAY 0x%llx size 0x%llx -> guest 0x%llx / 0x%llx\n",
                    (unsigned long long)img->dynlib.init_fn,
                    (unsigned long long)img->dynlib.init_array,
                    (unsigned long long)img->dynlib.init_array_sz,
                    (unsigned long long)((uint64_t)(uintptr_t)img->base + img->dynlib.init_fn),
                    (unsigned long long)((uint64_t)(uintptr_t)img->base + img->dynlib.init_array));
            const char *rela_ref = getenv("P2_RELA_REF");
            if (rela_ref && rela_ref[0]) {
                uint64_t target = strtoull(rela_ref, NULL, 16);
                uint64_t slots[8];
                /* The RELA addends are offsets from the guest's image base (measured: slot
                 * 0xc51640 has addend 0xd32ed0, which is guest 0x40d32ed0), so the target is
                 * converted the same way and the slots come back as offsets too. */
                uint64_t gbase = (uint64_t)(uintptr_t)img->base;
                unsigned n = p2_dynlib_find_reference(&img->dynlib, 0, target - gbase, slots, 8);
                fprintf(stderr, "[rela] %u slot(s) hold 0x%llx\n",
                        n, (unsigned long long)target);
                for (unsigned i = 0; i < n && i < 8; i++)
                    fprintf(stderr, "[rela] slot 0x%llx holds 0x%llx\n",
                            (unsigned long long)(gbase + slots[i]),
                            (unsigned long long)*(volatile uint64_t *)(uintptr_t)(img->base +
                                                                                  slots[i]));
            }
        } else {
            fprintf(stderr, "[boot] import names unavailable: %s\n", err);
            err[0] = 0;
        }
    }
    fclose(f);

    if (alloc_guest_stack(img, err, err_len) != 0)
        return -1;
    return 0;
}

/* Number of guest imports served by a real implementation, and of those answered
 * 0; printed at the end of a run so the summary says how far the HLE reaches. */
/* P2_IMPORT_SUMMARY=1: which exports answered 0, by call count. Those are the
 * calls whose result is the runtime's 0 rather than the module's answer, so a
 * later stop can be attributed to a missing module from the run itself. Silent
 * unless the switch is set. */
#define P2_UNIMPL_SLOTS 64
static struct {
    uint64_t nid;
    char lib[20];
    unsigned calls;
    uint64_t first_caller;
} g_unimpl[P2_UNIMPL_SLOTS];
static unsigned g_unimpl_used;

static void note_unimplemented(uint64_t nid, const char *lib, uint64_t caller)
{
    for (unsigned i = 0; i < g_unimpl_used; i++) {
        if (g_unimpl[i].nid == nid) {
            g_unimpl[i].calls++;
            return;
        }
    }
    if (g_unimpl_used >= P2_UNIMPL_SLOTS)
        return;
    g_unimpl[g_unimpl_used].nid = nid;
    g_unimpl[g_unimpl_used].calls = 1;
    g_unimpl[g_unimpl_used].first_caller = caller;
    snprintf(g_unimpl[g_unimpl_used].lib, sizeof(g_unimpl[0].lib), "%s", lib ? lib : "?");
    g_unimpl_used++;
}

/* P2_TRIE_DBG=1: which imports the run is actually spending its calls on, by
 * count. A run that is alive but never opens a video port is either looping in
 * one platform call or not reaching graphics at all, and the tally says which;
 * silent unless the switch is set. */
#define P2_HOT_SLOTS 32768
static unsigned g_import_counts[P2_HOT_SLOTS];

/* Which guest call site is doing the calling, not just which export: a run that
 * spends millions of calls in one place is looping there, and the address names
 * the loop. Bounded, hashed on (import index, caller). */
#define P2_SITE_SLOTS 4096
static struct {
    uint32_t index;
    uint64_t caller;
    unsigned calls;
} g_sites[P2_SITE_SLOTS];

static void note_site(uint32_t index, uint64_t caller)
{
    size_t h = (size_t)((index * 2654435761u) ^ (caller >> 2)) % P2_SITE_SLOTS;
    for (size_t i = 0; i < 8; i++) {
        size_t at = (h + i) % P2_SITE_SLOTS;
        if (g_sites[at].calls == 0 || (g_sites[at].index == index && g_sites[at].caller == caller)) {
            g_sites[at].index = index;
            g_sites[at].caller = caller;
            g_sites[at].calls++;
            return;
        }
    }
}

static void report_hot_sites(void)
{
    const char *on = getenv("P2_TRIE_DBG");
    if (!on || !*on || *on == '0' || !g_image || !g_image->has_dynlib)
        return;
    write_str("[boot] hottest call sites:\n");
    char line[240];
    for (int rank = 0; rank < 10; rank++) {
        unsigned best = 0;
        size_t best_at = 0;
        for (size_t i = 0; i < P2_SITE_SLOTS; i++)
            if (g_sites[i].calls > best) {
                best = g_sites[i].calls;
                best_at = i;
            }
        if (!best)
            break;
        g_sites[best_at].calls = 0;
        char lib[64] = "?";
        char nid_text[32] = "?";
        uint64_t nid = 0;
        p2_dynlib_describe_import(&g_image->dynlib, g_sites[best_at].index, lib, sizeof(lib), &nid,
                                  nid_text, sizeof(nid_text));
        snprintf(line, sizeof(line), "[boot]   %u x %s NID 0x%016llx from guest 0x%llx\n", best, lib,
                 (unsigned long long)nid, (unsigned long long)g_sites[best_at].caller);
        write_str(line);
    }
}

static void report_hot_imports(unsigned total)
{
    const char *on = getenv("P2_TRIE_DBG");
    if (!on || !*on || *on == '0' || !g_image || !g_image->has_dynlib)
        return;
    char line[240];
    snprintf(line, sizeof(line), "[boot] %u import call(s); hottest exports:\n", total);
    write_str(line);
    for (int rank = 0; rank < 15; rank++) {
        unsigned best = 0, best_i = 0;
        for (unsigned i = 0; i < P2_HOT_SLOTS; i++) {
            if (g_import_counts[i] > best) {
                best = g_import_counts[i];
                best_i = i;
            }
        }
        if (!best)
            break;
        g_import_counts[best_i] = 0;
        char lib[64] = "?";
        char nid_text[32] = "?";
        uint64_t nid = 0;
        p2_dynlib_describe_import(&g_image->dynlib, best_i, lib, sizeof(lib), &nid, nid_text,
                                  sizeof(nid_text));
        snprintf(line, sizeof(line), "[boot]   %u x %s NID 0x%016llx (index %u)\n", best, lib,
                 (unsigned long long)nid, best_i);
        write_str(line);
    }
}

static void report_hle_stats(void)
{
    unsigned served = 0, unanswered = 0;
    p2_hle_stats(&served, &unanswered);
    char line[200];
    snprintf(line, sizeof(line),
             "[boot] HLE: %u export(s) implemented; %u call(s) served, %u answered 0\n",
             p2_hle_export_count(), served, unanswered);
    write_str(line);
    snprintf(line, sizeof(line),
             "[boot] FS: %llu import(s) had to find their thread by tid, 0 = all by TCB index\n",
             g_fs_pair_misses);
    write_str(line);
    /* The repeatable fetch probe used to say nothing when it never fired, and a run that
     * ended before the probed function was reached reads exactly like a function that is
     * never called. The summary states the hit count for every armed probe, so a zero is a
     * measured zero (2026-12-07: the title scene's state-2 handler is only reached ~10 s in,
     * so every 8-9 s probe of the front end reported a false zero). */
    if (g_code_count_target) {
        p2_code_count_format(line, sizeof(line), g_code_count_hits,
                             (unsigned long long)(g_code_count_target -
                                  (g_image ? (uint64_t)(uintptr_t)g_image->base : 0)),
                             g_code_count_max, (unsigned long long)g_code_count_last_rdi);
        write_str(line);
        p2_code_count_page_format(line, sizeof(line),
                                  (unsigned long long)g_code_count_page_armed,
                                  g_code_count_offtarget);
        write_str(line);
        if (g_code_count_crosses) {
            snprintf(line, sizeof(line),
                     "[gate] code count page 0x%llx: %u instruction(s) crossed into the page "
                     "from the page before and were stepped, not counted\n",
                     (unsigned long long)g_code_count_page_armed, g_code_count_crosses);
            write_str(line);
        }
    }
    const char *summary = getenv("P2_IMPORT_SUMMARY");
    if (!summary || !*summary || *summary == '0')
        return;
    for (unsigned i = 0; i < g_unimpl_used; i++) {
        snprintf(line, sizeof(line),
                 "[boot] unimplemented %u call(s): %s NID 0x%016llx, first from guest 0x%llx\n",
                 g_unimpl[i].calls, g_unimpl[i].lib, (unsigned long long)g_unimpl[i].nid,
                 (unsigned long long)g_unimpl[i].first_caller);
        write_str(line);
    }
}

/* Every import call lands here, through the trampoline in boot/dispatch.c, with
 * the guest's argument registers and return address intact. The stub's index
 * names a PLT relocation, whose symbol record gives the library and NID the call
 * needs; a module that implements that pair runs with the guest's own arguments
 * and its result goes back in rax. An unimplemented import answers 0 and says
 * so in the trace. */
/* Per thread, for the same reason as g_active_caller, and written only once FS is
 * back on the host's (a `__thread` store while FS is the guest TCB lands in guest
 * memory: the 2026-12-06 (dg) defect). */
static __thread uint64_t g_last_guest_rbp;

uint64_t p2_guest_last_rbp(void) { return g_last_guest_rbp; }

/* The tail of one thread's imports, for a gated report raised from inside an HLE
 * export (a NULL %s in the guest's own log): it says which calls that thread made
 * just before the line that is wrong. */
void p2_ring_dump_tid(long tid, unsigned count)
{
    if (!import_ring_on())
        return;
    unsigned n = g_ring_count < P2_IMPORT_RING ? g_ring_count : P2_IMPORT_RING;
    unsigned found = 0;
    for (unsigned k = n; k > 0 && found < count; k--) {
        unsigned idx = (g_ring_count - k) % P2_IMPORT_RING;
        if (g_ring[idx].tid != tid)
            continue;
        char line[160];
        snprintf(line, sizeof(line), "[gate]   last import [%u] %.19s#%llx <- guest 0x%llx\n",
                 found, g_ring[idx].lib, g_ring[idx].nid, g_ring[idx].caller);
        write_str(line);
        found++;
    }
}

/* P2_CANARY_WATCH=<hex guest address>: name every change to an 8-byte word the
 * guest is expected to keep, and split it by which side was running. Sampled once
 * before the handler and once after it, so a change reported by phase 0 happened
 * while guest code ran (after the previous import returned) and a change reported
 * by phase 1 happened inside the import whose name it prints. Two loads and a
 * compare per import, so it can stay armed across a 200-million-call run; the
 * first twelve changes are reported and the rest are suppressed. */
static void canary_watch_sample(int phase, const char *lib, const char *name, int64_t tag,
                                uint64_t caller)
{
    /* Per thread: the word being watched belongs to one thread's frame, and a
     * shared `seen` made two threads report each other's transitions. */
    static __thread const char *spec;
    static __thread uint64_t addr, seen;
    static __thread int reports;
    if (!spec) {
        const char *v = getenv("P2_CANARY_WATCH");
        spec = (v && *v && *v != '0') ? v : "-";
        addr = (*spec == '-') ? 0 : strtoull(spec, NULL, 16);
    }
    if (!addr || reports >= 4096 || !p2_hle_guest_pointer(addr, 8))
        return;
    uint64_t now = *(const uint64_t *)(uintptr_t)addr;
    if (now == seen)
        return;
    char line[256];
    snprintf(line, sizeof(line),
             "[canary] thread %ld guest 0x%llx: 0x%llx -> 0x%llx by %s %s.%s (import #%lld served "
             "for guest 0x%llx)\n",
             (long)syscall(SYS_gettid), (unsigned long long)addr, (unsigned long long)seen,
             (unsigned long long)now, phase ? "the runtime inside" : "guest code after",
             lib ? lib : "?", name ? name : "?", (long long)tag, (unsigned long long)caller);
    write_str(line);
    seen = now;
    reports++;
}

/* P2_NO_STACK_PROTECTOR: the epilogue runs after FS is back on the guest TCB, where
 * `%fs:0x28` is the guest's guard rather than this function's (see the macro). The
 * buffers below are written only through `snprintf` with their own size. */
P2_NO_STACK_PROTECTOR p2_dispatch_result p2_import_call(uint32_t index, uint64_t a1, uint64_t a2,
                                                        uint64_t a3, uint64_t a4, uint64_t a5,
                                                        uint64_t a6, uint64_t guest_rsp,
                                                        uint64_t guest_return)
{
    /* The guest's floating-point argument registers, read before anything else
     * can disturb them: SysV keeps a double argument in xmm0 regardless of which
     * integer registers are used, so this is the only place they are still the
     * guest's. Capture costs four register moves and runs on every import. */
    p2_hle_fp_args fp_args;
    __asm__ __volatile__("movq %%xmm0, %0\n\tmovq %%xmm1, %1\n\tmovq %%xmm2, %2\n\tmovq %%xmm3, %3"
                         : "=r"(fp_args.xmm[0]), "=r"(fp_args.xmm[1]), "=r"(fp_args.xmm[2]),
                           "=r"(fp_args.xmm[3])
                         :
                         : "xmm0", "xmm1", "xmm2", "xmm3");
    /* The continuation is the eighth argument and the sixth guest argument the
     * seventh, so both arrive in the trampoline's outgoing argument area
     * (boot/dispatch.h). They are used where the compiler put them: this
     * function's own calls take their outgoing area below rsp, so nothing here
     * writes the slots above rbp. A 2026-12-06 run resumed at the guest TCB
     * 0x20800000 and looked like this area being reused, but a watchpoint on the
     * clobbered slot showed the write was the thread-local store below, made while
     * FS still held the guest TCB; the FS order was the fix, and a register pin
     * here changed nothing but the frame layout (dg). */
    /* Called from guest code, so FS is the guest's TCB: restore the host's
     * before touching libc, and put the guest's back before returning. */
    uint64_t guest_fs = fs_get();
    /* Restore the host's TLS base *before* touching any thread-local: glibc keeps
     * its static TLS at negative offsets from the base, so a write to a `__thread`
     * variable while FS is the guest TCB lands inside guest memory. Measured: the
     * store to t_guest_thread_fs put 0x20800000 (the TCB) at guest stack
     * 0x207fff58, which is the return address of the constructor `_init` had
     * called, and the guest then resumed at 0x20800000 (SIGSEGV at the ninth
     * import). The offset depends on the set of thread-locals, so the corruption
     * appeared only after an unrelated edit added some. */
    uint64_t host_fs = host_fs_for(guest_fs);
    if (host_fs)
        fs_set(host_fs);
    t_guest_thread_fs = guest_fs;
    t_guest_stack = guest_rsp;
    /* The guest's frame pointer, for reports that need to look at its locals. Read
     * here, after the FS switch: rbp still holds the guest's value (nothing has
     * called anything yet) and the store is a `__thread` one. */
    __asm__ volatile("mov %%rbp, %0" : "=r"(g_last_guest_rbp));

    canary_watch_sample(0, g_last_lib, g_last_exp_name, (int64_t)g_last_import_index,
                        g_last_import_caller);

    g_imports_seen++;
    g_last_import_index = (int)index;
    if ((index & 0x7fffffffu) < P2_HOT_SLOTS)
        g_import_counts[index & 0x7fffffffu]++;

    char lib_buf[20] = "?";
    char nid_text[32] = "?";
    const char *how = "stub";
    unsigned tag = index & 0x7fffffffu;
    if (index & 0x80000000u)
        how = "GOT";
    const p2_import_meta *meta = import_meta(index);
    uint64_t nid = 0;
    const char *lib = lib_buf;
    if (meta) {
        nid = meta->nid;
        lib = meta->lib;
    } else {
        /* Past the cache: the same call, resolved the slow way. */
        if (g_image && g_image->has_dynlib) {
            if (index & 0x80000000u)
                p2_dynlib_describe_symbol(&g_image->dynlib, tag, lib_buf, sizeof(lib_buf), &nid,
                                          nid_text, sizeof(nid_text));
            else
                p2_dynlib_describe_import(&g_image->dynlib, index, lib_buf, sizeof(lib_buf), &nid,
                                          nid_text, sizeof(nid_text));
        }
    }
    uint64_t guest_caller =
        g_image ? guest_return - (uint64_t)(uintptr_t)g_image->base : guest_return;
    note_site(index & 0x7fffffffu, guest_caller);
    if (import_ring_on()) {
        p2_ring_entry *e = &g_ring[g_ring_count % P2_IMPORT_RING];
        snprintf(e->lib, sizeof(e->lib), "%s", lib);
        e->nid = nid;
        e->caller = guest_caller;
        e->tid = (long)syscall(SYS_gettid);
        /* The first import of the run comes from the guest entry point, so its thread is
         * the one whose tail answers "what did the app do last". */
        if (!g_main_tid)
            g_main_tid = e->tid;
        g_ring_count++;
    }

    /* The start-up gate: guest 0x642ab7 spins on obj+0x11 and, once set, pumps
     * obj->[0x2c8][i]->vtable+0x30 for i < obj->[0x2d0]. The object arrives in
     * r13, which our handler cannot read (the register is clobbered before C
     * runs), but the caller's frame sits directly under ours on the guest stack,
     * so scanning upward from our frame pointer finds the saved callee-saved
     * registers and locals. A candidate is only reported when it carries that
     * object's own signature: a bounded count at +0x2d0 and a valid array at
     * +0x2c8. Gated. */
    if (guest_caller == 0x642ab7) {
        const char *on = getenv("P2_TRIE_DBG");
        static unsigned probes;
        if (on && *on && *on != '0' && probes < 2) {
            probes++;
            const uint64_t *fp = (const uint64_t *)__builtin_frame_address(0);
            gate_log("[gate] caller 0x%llx frame scan:\n", (unsigned long long)guest_caller);
            for (int i = 0; i < 64; i++) {
                if (!p2_hle_guest_pointer((uint64_t)(uintptr_t)(fp + i), 8))
                    break;
                uint64_t v = fp[i];
                if (!v || !p2_hle_guest_pointer(v, 0x300))
                    continue;
                const uint64_t *o = (const uint64_t *)(uintptr_t)v;
                uint32_t count = *(const uint32_t *)(uintptr_t)(v + 0x2d0);
                uint64_t array = o[0x2c8 / 8];
                if (count == 0 || count > 64 || !array || !p2_hle_guest_pointer(array, 8))
                    continue;
                uint64_t first = *(const uint64_t *)(uintptr_t)array;
                if (!first || !p2_hle_guest_pointer(first, 8))
                    continue;
                if (!g_watch_page && getenv("P2_GATE_WATCH")) {
                    g_watch_page = (uintptr_t)v & ~(uintptr_t)0xfff;
                    if (mprotect((void *)g_watch_page, 4096, PROT_READ) == 0)
                        gate_log("[gate] watching page 0x%llx (object 0x%llx)\n",
                                (unsigned long long)g_watch_page, (unsigned long long)v);
                    else
                        g_watch_page = 0;
                }
                /* The writer at guest 0x642e70 has no direct xref, so it is reached through a
                 * relocated pointer table. The image is mapped in this process, so scanning it for
                 * that address names every table that can call it. Gated. */
                if (probes == 1 && g_image && g_image->base) {
                    const uint64_t want = (uint64_t)(uintptr_t)g_image->base + 0x642e70;
                    const uint64_t *base = (const uint64_t *)(uintptr_t)g_image->base;
                    size_t qwords = g_image->span / 8;
                    gate_log("[gate]   tables holding 0x%llx:", (unsigned long long)want);
                    for (size_t k = 0; k < qwords; k++)
                        if (base[k] == want)
                            gate_log(" 0x%zx", k * 8);
                    write_str("\n");
                }
                if (probes == 1) {
                    const uint64_t *eo = (const uint64_t *)(uintptr_t)v;
                    uint64_t evt = eo[0];
                    gate_log("[gate]   engine vtable 0x%llx:", (unsigned long long)evt);
                    if (p2_hle_guest_pointer(evt, 0x60)) {
                        const uint64_t *ev = (const uint64_t *)(uintptr_t)evt;
                        for (int k = 0; k < 24; k++)
                            gate_log(" +%#04x=0x%llx", k * 8, (unsigned long long)ev[k]);
                    }
                    gate_log("\n[gate]   engine fields 0x08..0x30:%s\n", "");
                }
                if (probes == 1 && p2_hle_guest_pointer(
                                       *(const uint64_t *)(uintptr_t)first, 0x40)) {
                    const uint64_t *vt = (const uint64_t *)(uintptr_t) *
                                         (const uint64_t *)(uintptr_t)first;
                    gate_log("[gate]   device vtable:");
                    for (int k = 0; k < 8; k++)
                        gate_log(" +%#04x=0x%llx", k * 8, (unsigned long long)vt[k]);
                    write_str("\n");
                }
                gate_log("[gate]   slot %02d: obj 0x%llx byte11 %u count %u array 0x%llx "
                                "first 0x%llx vtable 0x%llx\n",
                        i, (unsigned long long)v,
                        (unsigned)*(const unsigned char *)(uintptr_t)(v + 0x11), count,
                        (unsigned long long)array, (unsigned long long)first,
                        (unsigned long long)*(const uint64_t *)(uintptr_t)first);
            }
        }
    }

    /* Diagnostic: watch a guest frame slot across an import call. */
    const int watch = watch_on() && guest_caller >= 0x8d7b00 && guest_caller < 0x8d7c00;
    uint64_t watch_rbp = 0, watch_slot_before = 0;
    if (watch) {
        uint64_t rsp_now;
        __asm__ volatile("mov %%rsp, %0" : "=r"(rsp_now));
        watch_rbp = p2_guest_last_rbp();
        if (watch_rbp && p2_hle_guest_pointer(watch_rbp - 0x38, 0x40))
            watch_slot_before = *(const uint64_t *)(uintptr_t)(watch_rbp - 0x30);
        gate_log("[watch] caller 0x%llx rsp 0x%llx rbp 0x%llx [rbp-0x30] 0x%llx %s\n",
                (unsigned long long)guest_caller, (unsigned long long)rsp_now,
                (unsigned long long)watch_rbp, (unsigned long long)watch_slot_before,
                (rsp_now > watch_rbp - 0x30) ? "SLOT-BELOW-RSP" : "slot-above-rsp");
    }

    const p2_hle_export *exp = meta ? meta->exp : p2_hle_lookup(lib, nid);
    /* An export that returns a double or float is not in the integer table: its
     * result has to come back in xmm0, which only the trampoline can do. */
    const p2_hle_fp_export *fexp = meta ? meta->fexp : (exp ? NULL : p2_hle_lookup_fp(lib, nid));
    const char *exp_name =
        exp ? exp->name : (fexp ? fexp->name : "(unimplemented)");
    uint64_t result = 0;
    if (exp && !memory_args_look_like_pointers(meta ? meta->mem_rule : memory_rule_for(exp->name),
                                               a1, a2, a3)) {
        /* The call itself is real, but an argument is a register leftover: this
         * build's constructor-array walk calls import stubs with no arguments at
         * all, so the previous import's registers arrive here (2026-12-04:
         * `wcslen(0x1002, 0x20800000)`, which faulted inside the HLE). Answer
         * with the empty case and say so, instead of faulting where no guest
         * code pointed. */
        if (g_bad_args_reports < 12) {
            fprintf(stderr,
                    "[hle] %s.%s(0x%llx, 0x%llx, 0x%llx) from guest 0x%llx: argument is not a "
                    "guest pointer, answered with the empty case\n",
                    lib, exp->name, (unsigned long long)a1, (unsigned long long)a2,
                    (unsigned long long)a3, (unsigned long long)guest_caller);
            g_bad_args_reports++;
        }
        p2_hle_note_call(0);
    } else if (exp) {
        g_active_caller = guest_caller;
        t_active_lib = lib;
        t_active_name = exp->name;
        t_active_args[0] = a1;
        t_active_args[1] = a2;
        t_active_args[2] = a3;
        t_active_caller = guest_caller;
        t_active = 1;
        prof_note_call((int)syscall(SYS_gettid), lib, exp->name, guest_caller);
        {
            int tracing = gpu_trace_on() && gpu_trace_lib(lib);
            double t0 = tracing ? trace_now_ms() : 0.0;
            result = exp->fn(a1, a2, a3, a4, a5, a6);
            if (tracing)
                fprintf(stderr,
                        "[gpu] %9.3f ms (+%.3f) %s.%s(0x%llx, 0x%llx, 0x%llx) -> 0x%llx from guest "
                        "0x%llx\n",
                        trace_now_ms(), trace_now_ms() - t0, lib, exp->name, (unsigned long long)a1,
                        (unsigned long long)a2, (unsigned long long)a3,
                        (unsigned long long)result, (unsigned long long)guest_caller);
        }
        if (watch && watch_rbp && p2_hle_guest_pointer(watch_rbp - 0x38, 0x40)) {
            uint64_t after = *(const uint64_t *)(uintptr_t)(watch_rbp - 0x30);
            gate_log("[watch]   after %s: [rbp-0x30] 0x%llx%s\n", exp->name,
                    (unsigned long long)after, after != watch_slot_before ? "  <== CHANGED" : "");
        }
        t_active = 0;
        g_active_import[0] = 0;
        g_active_caller = 0;
        p2_hle_note_call(1);
    } else if (fexp) {
        g_active_caller = guest_caller;
        t_active_lib = lib;
        t_active_name = fexp->name;
        t_active_args[0] = a1;
        t_active_args[1] = a2;
        t_active_args[2] = a3;
        t_active_caller = guest_caller;
        t_active = 1;
        prof_note_call((int)syscall(SYS_gettid), lib, fexp->name, guest_caller);
        p2_fp_bits fp = fexp->fn(a1, a2, a3, a4, a5, a6, &fp_args);
        /* The bits go straight into the registers the ABI returns them in, with no
         * conversion and no memory in between: xmm0 for a double, xmm1 for the
         * second half of a two-double struct. The C epilogue after this point is
         * pops and a ret; it touches no xmm register. */
        __asm__ __volatile__("movq %0, %%xmm0\n\tmovq %1, %%xmm1" : : "r"(fp.f0), "r"(fp.f1)
                             : "xmm0", "xmm1");
        t_active = 0;
        g_active_import[0] = 0;
        g_active_caller = 0;
        p2_hle_note_call(1);
    } else {
        p2_hle_note_call(0);
        note_unimplemented(nid, lib, guest_caller);
        /* P2_IMPORT_ARGS names what an unimplemented import was handed, including any
         * guest string among the first three arguments: that is how a stub's identity
         * (and the message an error dialog was about to show) is established without
         * guessing from the NID. */
        {
            /* This guest imports more than 48 distinct unimplemented NIDs, so the
             * original 48-slot table filled before the late one-shot calls (the
             * kernel file family, at 0x913xxx) were reached and the gate could not
             * name them. */
            static uint64_t seen[96];
            static int seen_n;
            const char *g2 = getenv("P2_IMPORT_ARGS");
            int fresh = 1;
            for (int i = 0; i < seen_n; i++)
                if (seen[i] == nid)
                    fresh = 0;
            if (g2 && *g2 && *g2 != '0' && fresh && seen_n < 96) {
                seen[seen_n++] = nid;
                char text[3][72];
                const uint64_t args[3] = {a1, a2, a3};
                for (int i = 0; i < 3; i++) {
                    int k = 0;
                    text[i][0] = 0;
                    if (args[i] && p2_hle_guest_pointer(args[i], 1)) {
                        for (; k < 60; k++) {
                            if (!p2_hle_guest_pointer(args[i] + (uint64_t)k, 1)) {
                                k = 0;
                                break;
                            }
                            char c = *(const char *)(uintptr_t)(args[i] + (uint64_t)k);
                            if (!c)
                                break;
                            if (c < 0x20 || c > 0x7e) {
                                k = 0;
                                break;
                            }
                            text[i][k] = c;
                        }
                        text[i][k] = 0;
                    }
                }
                fprintf(stderr,
                        "[args] %s NID 0x%016llx from guest 0x%llx: (0x%llx \"%s\", 0x%llx "
                        "\"%s\", 0x%llx \"%s\")\n",
                        lib, (unsigned long long)nid, (unsigned long long)guest_caller,
                        (unsigned long long)a1, text[0], (unsigned long long)a2, text[1],
                        (unsigned long long)a3, text[2]);
            }
        }
    }

    /* The ready handler at guest 0x642e70 is registered through the wrapper at
     * 0x654df0; whatever imports that wrapper calls are the event source the guest
     * expects to fire it. Each distinct one is reported once. Gated. */
    {
        if (gate_on() && guest_caller >= 0x654df0 && guest_caller < 0x654e70) {
            static char seen[24][64];
            static int nseen;
            char id[64];
            snprintf(id, sizeof(id), "%.15s.%.15s#%016llx", lib, exp ? exp->name : "?",
                     (unsigned long long)nid);
            int known = 0;
            for (int i = 0; i < nseen; i++)
                if (strcmp(seen[i], id) == 0) {
                    known = 1;
                    break;
                }
            if (!known && nseen < 24) {
                snprintf(seen[nseen++], sizeof(seen[0]), "%s", id);
                gate_log("[gate] waiter calls %s NID 0x%016llx from guest 0x%llx -> 0x%llx\n", id,
                        (unsigned long long)nid, (unsigned long long)guest_caller,
                        (unsigned long long)result);
            }
        }
    }

    /* P2_TRACE_LOADER=1: the guest opens its resource bundle (/app0/game_data/main.rsb) and then
     * issues no reads at all, so the calls it makes *around* that open are the record of why the
     * load stalls. Arming on that open and printing the next 400 import calls shows the exact
     * sequence, including an unimplemented import that answers 0 and ends the load silently. */
    /* P2_WATCH_NID=0x...,0x...: print every call to those NIDs, implemented or not, with no
     * budget. The import-call log is bounded, so "this export is never called" needs a probe that
     * cannot be spent by the first 40 calls of the run. */
    {
        static int loaded;
        static uint64_t want[4];
        static int nwant;
        if (!loaded) {
            loaded = 1;
            const char *e = getenv("P2_WATCH_NID");
            if (e) {
                const char *p2 = e;
                while (*p2 && nwant < 4) {
                    char *end = NULL;
                    const uint64_t v = strtoull(p2, &end, 0);
                    if (end == p2)
                        break;
                    want[nwant++] = v;
                    p2 = (*end == ',') ? end + 1 : end;
                }
            }
        }
        for (int i = 0; i < nwant; i++) {
            if (want[i] != nid)
                continue;
            fprintf(stderr,
                    "[watch] %9.3f ms NID 0x%016llx (%s.%s) called from guest 0x%llx with 0x%llx, "
                    "0x%llx, 0x%llx\n",
                    trace_now_ms(), (unsigned long long)nid, lib,
                    exp ? exp->name : "unimplemented",
                    (unsigned long long)guest_caller, (unsigned long long)a1,
                    (unsigned long long)a2, (unsigned long long)a3);
            break;
        }
    }

    /* P2_IMPORT_STATS=1 counts every import call by index and prints the busiest ones at exit, so
     * the call rate of a per-frame import is read from one run instead of a breakpoint per
     * function. Diagnostic only: nothing in the guest path depends on it. */
    if (g_ip_stats_on && index < 8192) {
        g_ip_stats_counts[index]++;
        if (!g_ip_stats_names[index] && exp)
            g_ip_stats_names[index] = exp->name;
    }

    /* P2_THREAD_TRACE=<host tid>: every import call made by one thread, bounded. The thread that
     * reads the resource bundle is identified by P2_FIOS_TOTAL, and this is how its calls after the
     * last read are read back — a blockading wait shows up as the last call it made (or as no call at
     * all, which means it is spinning in guest code). */
    {
        static long want_tid = -1;
        static int left = -1;
        if (left == -1) {
            const char *e = getenv("P2_THREAD_TRACE");
            if (e && e[0] == 'd' && strcmp(e, "decomp") == 0)
                want_tid = g_prof_decomp_tid > 0 ? g_prof_decomp_tid : -1;
            else
                want_tid = (e && e[0]) ? strtol(e, NULL, 0) : -1;
            if (want_tid <= 0)
                want_tid = -1;
            left = want_tid > 0 ? 600 : 0;
        }
        if (left > 0 && want_tid <= 0 && g_prof_decomp_tid > 0) {
            want_tid = g_prof_decomp_tid;
            fprintf(stderr, "[tid] following the decompressor thread, host tid %ld\n", want_tid);
        }
        if (left > 0 && want_tid > 0 && (long)syscall(SYS_gettid) == want_tid) {
            left--;
            fprintf(stderr, "[tid] %s.%s(0x%llx, 0x%llx, 0x%llx) from guest 0x%llx -> 0x%llx\n", lib,
                    exp ? exp->name : "unimplemented", (unsigned long long)a1,
                    (unsigned long long)a2, (unsigned long long)a3,
                    (unsigned long long)guest_caller, (unsigned long long)result);
        }
    }

    {
        static int loader_armed = -1;
        if (loader_armed == -1) {
            const char *e = getenv("P2_TRACE_LOADER");
            loader_armed = (e && e[0] && e[0] != '0') ? 0 : -2;
        }
        if (loader_armed == 0 && exp && strcmp(lib, "libSceFios2") == 0 &&
            strncmp(exp->name, "sceFiosFHOpen", 13) == 0)
            loader_armed = 400;
        if (loader_armed > 0) {
            loader_armed--;
            if (exp || fexp) {
                fprintf(stderr,
                        "[loader] %s.%s(0x%llx, 0x%llx, 0x%llx, 0x%llx) from guest 0x%llx -> "
                        "0x%llx\n",
                        lib, exp ? exp->name : fexp->name, (unsigned long long)a1,
                        (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)a4,
                        (unsigned long long)guest_caller, (unsigned long long)result);
            } else {
                char nid_text[32];
                describe_nid_text(index, nid_text, sizeof(nid_text));
                fprintf(stderr,
                        "[loader] %s UNIMPLEMENTED NID 0x%016llx (%s) called from guest 0x%llx "
                        "(0x%llx, 0x%llx, 0x%llx) -> 0\n",
                        lib, (unsigned long long)nid, nid_text, (unsigned long long)guest_caller,
                        (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3);
            }
        }
    }

    if (g_import_log_budget > 0) {
        g_import_log_budget--;
        char line[400];
        if (exp)
            snprintf(line, sizeof(line),
                     "[boot] import #%u %s.%s(0x%llx, 0x%llx, 0x%llx, ...) from guest 0x%llx -> "
                     "0x%llx\n",
                     tag, lib, exp->name, (unsigned long long)a1, (unsigned long long)a2,
                     (unsigned long long)a3, (unsigned long long)guest_caller,
                     (unsigned long long)result);
        else {
            /* The base64 text is only printed here, so it is resolved here. */
            describe_nid_text(index, nid_text, sizeof(nid_text));
            snprintf(line, sizeof(line),
                     "[boot] import via %s #%u: %s NID 0x%016llx (%s#...) called from guest 0x%llx "
                     "(0x%llx, 0x%llx) -> 0 (unimplemented)\n",
                     how, tag, lib, (unsigned long long)nid, nid_text,
                     (unsigned long long)guest_caller, (unsigned long long)a1,
                     (unsigned long long)a2);
        }
        write_str(line);
    }
    /* P2_TRIE_DBG=1: watch the Wwise engine singleton (guest 0xd23d30). Wwise uses
     * it as `engine + 0x8c0` and faults when it is 0, so a run should say whether
     * anything ever creates it and what the creating call looked like. */
    {
        static int watch = -1;
        static uint64_t last;
        if (watch < 0) {
            const char *v = getenv("P2_TRIE_DBG");
            watch = v && v[0] && v[0] != '0';
        }
        /* Sample cheaply: the first imports and every libSceAudioOut call, so the
         * watch itself cannot change the timing of a 14-million-call run. */
        if (watch && (tag < 100 || strcmp(lib, "libSceAudioOut") == 0) &&
            p2_hle_guest_pointer(0xd23d30ull, 8)) {
            uint64_t now = *(const uint64_t *)(uintptr_t)0xd23d30ull;
            if (now != last) {
                char w[220];
                snprintf(w, sizeof(w),
                         "[ak] engine base 0xd23d30: 0x%llx -> 0x%llx at import #%u (%s %s) from guest "
                         "0x%llx\n",
                         (unsigned long long)last, (unsigned long long)now, tag, lib,
                         exp_name, (unsigned long long)guest_caller);
                write_str(w);
                last = now;
            }
        }
    }
    g_last_lib = lib;
    g_last_exp_name = exp_name;
    g_last_nid = nid;
    if (!meta) {
        /* lib_buf is this frame's: keep the copy the report will read. */
        snprintf(g_last_lib_uncached, sizeof(g_last_lib_uncached), "%s", lib);
        g_last_lib = g_last_lib_uncached;
    }
    g_last_import_caller = guest_caller;
    g_last_import_returned = result;
    static unsigned traced;
    if (trace_stub_is(tag) && traced < 8) {
        traced++;
        char line[256];
        int n = snprintf(line, sizeof(line),
                         "[stub] %u(%#llx, %#llx, %#llx, %#llx) -> %#llx from guest %#llx",
                         (unsigned)tag, (unsigned long long)a1, (unsigned long long)a2,
                         (unsigned long long)a3, (unsigned long long)a4,
                         (unsigned long long)result,
                         (unsigned long long)guest_return);
        if (a1 && p2_hle_guest_pointer(a1, 2) && n > 0 && n < (int)sizeof(line) - 64) {
            const uint16_t *u = (const uint16_t *)(uintptr_t)a1;
            n += snprintf(line + n, sizeof(line) - (size_t)n, " units");
            for (int i = 0; i < 8 && n < (int)sizeof(line) - 8; i++)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %04x", u[i]);
        }
        if (n > 0 && n < (int)sizeof(line) - 1) {
            line[n++] = '\n';
            line[n] = 0;
            write_str(line);
        }
    }

    {
        static unsigned import_trace_seen;
        if (trace_import_matches(exp_name, &import_trace_seen)) {
            char t[224];
            int tn = snprintf(t, sizeof(t),
                              "[import] %s %s(%#llx, %#llx, %#llx, %#llx) -> %#llx from guest %#llx\n",
                              lib, exp_name, (unsigned long long)a1, (unsigned long long)a2,
                              (unsigned long long)a3, (unsigned long long)a4,
                              (unsigned long long)result, (unsigned long long)guest_return);
            if (tn > 0 && tn < (int)sizeof(t))
                write_str(t);
        }
    }

    /* exit()/abort()/_exit() do not return on the PS4, so they do not return
     * here: the handler asked the harness to stop and this jumps out of the
     * guest stack entirely instead of resuming a process that asked to die. */
    if (p2_runtime_exit_requested()) {
        restore_host_fs();
        if (g_guest_exit_jump_ready)
            siglongjmp(g_guest_jump, 1);
        return (p2_dispatch_result){ 0, guest_return };
    }

    canary_watch_sample(1, lib, exp_name, (int64_t)tag, guest_caller);

    /* The trampoline continues through here. The continuation travels in rdx,
     * not in a shared slot: two guest threads serve imports at once, and a global
     * let one thread's store replace the other's continuation (2026-12-05).
     * Nothing else runs between here and the jump. */
    fs_set(guest_fs);
    return (p2_dispatch_result){ result, guest_return };
}

int p2_boot_patch_imports(p2_image *img, char *err, size_t err_len)
{
    /* A page of our own for the dispatcher, just above the image: close enough
     * for the two-byte relative jump each stub becomes. */
    uintptr_t at = (uintptr_t)(((uintptr_t)img->base + img->span + 0x1000) & ~(uintptr_t)0xfff);
    void *page = mmap((void *)at, 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (page == MAP_FAILED || (uintptr_t)page != at) {
        snprintf(err, err_len, "cannot map the import dispatcher at 0x%llx: %s", (unsigned long long)at,
                 strerror(errno));
        return -1;
    }
    g_dispatcher = (uintptr_t)page;

    unsigned char *d = page;
    p2_dispatch_emit(d, (uint64_t)(uintptr_t)&p2_import_call);
    /* The trampoline is emitted code with no unwind info, and a guest C++
     * exception has to unwind through it back to the guest frame. Its CIE+FDE go
     * in the tail of this page, close enough for the pcrel encoding. */
    p2_ehexcept_register_trampoline(g_dispatcher, g_dispatcher + P2_DISPATCH_SIZE,
                                    page + 0x10000 - 0x100, 0x100);
    g_stub_area = d + P2_DISPATCH_SIZE;
    p2_int3_install();
    g_stub_area_size = 0x10000 - P2_DISPATCH_SIZE;
    p2_ehexcept_set_thunk_range((uint64_t)(uintptr_t)g_stub_area,
                                (uint64_t)(uintptr_t)g_stub_area + g_stub_area_size);

    /* PS4 import stub: `jmp *GOT ; push index ; jmp resolver`. Replace the head
     * with `mov eax, index ; jmp dispatcher` and leave the rest unreachable. */
    size_t patched = 0;
    uint64_t first_at = 0, last_at = 0;
    for (uint64_t host = (uint64_t)(uintptr_t)img->base;
         host + 16 <= (uint64_t)(uintptr_t)img->base + img->span; host++) {
        unsigned char *p = (unsigned char *)(uintptr_t)host;
        if (p[0] != 0xff || p[1] != 0x25 || p[6] != 0x68 || p[11] != 0xe9)
            continue;
        int32_t disp;
        memcpy(&disp, p + 2, 4);
        uint64_t got_slot = (uint64_t)((int64_t)host + 6 + disp);
        if (got_slot < (uint64_t)(uintptr_t)img->base ||
            got_slot + 8 > (uint64_t)(uintptr_t)img->base + img->span)
            continue; /* not an import stub: a real indirect jump */
        uint32_t index;
        memcpy(&index, p + 7, 4);
        /* Tell a real import stub from a code sequence that merely looks like
         * one: the `push index` immediate must name a PLT entry whose relocation
         * points at the very slot the stub jumps through. Patching a lookalike
         * would rewrite live instructions, so it is reported and left alone. */
        uint64_t plt_slot = 0;
        if (img->has_dynlib &&
            (!p2_dynlib_plt_slot(&img->dynlib, index, &plt_slot) ||
             plt_slot != got_slot - (uint64_t)(uintptr_t)img->base)) {
            if (g_lookalike_reports < 8) {
                fprintf(stderr,
                        "[boot] 0x%llx looks like an import stub (index %u) but PLT entry %u points "
                        "elsewhere; left unpatched\n",
                        (unsigned long long)(host - (uint64_t)(uintptr_t)img->base), index, index);
                g_lookalike_reports++;
            }
            continue;
        }
        int32_t rel = (int32_t)((int64_t)g_dispatcher - (int64_t)(host + 10));
        p[0] = 0xb8; /* mov eax, index */
        memcpy(p + 1, &index, 4);
        p[5] = 0xe9; /* jmp dispatcher */
        memcpy(p + 6, &rel, 4);
        if (!patched)
            first_at = host - (uint64_t)(uintptr_t)img->base;
        last_at = host - (uint64_t)(uintptr_t)img->base;
        if (img->got_count < P2_MAX_GOT_LINKS) {
            img->got[img->got_count].slot = got_slot;
            img->got[img->got_count].stub = host;
            img->got_count++;
        }
        patched++;
        host += 15; /* skip the rest of this stub */
    }
    gate_log("[boot] stub table: guest 0x%llx..0x%llx, 16 bytes per stub\n",
            (unsigned long long)first_at, (unsigned long long)last_at);
    g_stub_lo = first_at;
    g_stub_hi = last_at + 16;
    return (int)patched;
}

void p2_image_unmap(p2_image *img)
{
    if (!img)
        return;
    if (img->has_dynlib)
        p2_dynlib_free(&img->dynlib);
    if (img->stack) {
        munmap(img->stack, img->stack_size);
        img->stack = NULL;
    }
    if (img->tcb) {
        munmap(img->tcb, 0x4000);
        img->tcb = NULL;
    }
    if (!img->base)
        return;
    if (munmap(img->base, img->span) == 0)
        img->base = NULL;
}

/* The entry contract, taken from the reference loader (bbport, src/probe.c):
 * the guest entry is `void entry(struct params *, void (*exit)(void))`, the
 * params block holds argc and argv, the call happens on the guest's own stack
 * with the stack pointer 16-byte aligned before the call, and the entry returns
 * by calling the exit callback — never by returning to the host. */
typedef struct {
    uint64_t argc;
    const char *argv[2];
} p2_entry_params;

void enter_on_stack(void *entry, void *arg0, void *arg1, void *stack_top);

__asm__(".text\n"
        ".globl enter_on_stack\n"
        ".type enter_on_stack,@function\n"
        "enter_on_stack:\n"
        "  push %rbp\n"
        "  mov %rsp, %rbp\n"
        "  and $-16, %rcx\n"   /* stack_top, 16-byte aligned */
        "  mov %rcx, %rsp\n"
        "  mov %rdi, %rax\n"   /* entry -> rax */
        "  mov %rsi, %rdi\n"   /* params -> first argument */
        "  mov %rdx, %rsi\n"   /* exit callback -> second argument */
        "  call *%rax\n"
        "  mov %rbp, %rsp\n"
        "  pop %rbp\n"
        "  ret\n"
        ".size enter_on_stack, .-enter_on_stack\n");

static void guest_exit(void)
{
    restore_host_fs();
    gate_log("\n[boot] the guest called its exit callback after %d import call(s) and %d trapped syscall(s)\n",
            g_imports_seen, g_syscalls_seen);
    report_hle_stats();
    p2_audio_out_shutdown();
        p2_pad_summary();
    p2_runtime_atexit_run();
    _exit(0);
}

void p2_boot_run(p2_image *img, int timeout_seconds)
{
    char err[256];
    g_image = img;
    /* timeout_seconds <= 0: no alarm. p2boot's default is 5 s; --play passes 0 so an
     * interactive window stays up until the guest exits or the window is closed. */
    g_timeout_seconds = timeout_seconds > 0 ? timeout_seconds : 0;
    fsgsbase_probe();
    p2_host_fs_capture();
    gate_log("[boot] FSGSBASE %s: an import switches FS with %s\n",
             g_fsgsbase == 1 ? "usable" : "not usable",
             g_fsgsbase == 1 ? "two instructions" : "arch_prctl syscalls");
    /* The binary is position independent, so a report's host addresses cannot be
     * turned into symbols without this: subtract it from any pc in this
     * executable and addr2line the offset against build/src/p2boot. */
    gate_log("[boot] this executable: p2_import_call at 0x%llx\n",
             (unsigned long long)(uintptr_t)&p2_import_call);

    if (install_handlers(err, sizeof(err)) != 0) {
        gate_log("[boot] %s\n", err);
        return;
    }
    int patched = p2_boot_patch_imports(img, err, sizeof(err));
    if (patched < 0) {
        gate_log("[boot] %s\n", err);
        return;
    }
    gate_log("[boot] %d import stub(s) wired to the dispatcher\n", patched);

    /* Every stub is `mov eax, index ; jmp dispatcher`, so a guest crash's stub
     * address names an index and nothing else. This prints the index-to-export
     * table so a report can be read without the called import in the trace
     * (2026-12-05: the Bink thread's ud2 named stub index 510). */
    if (getenv("P2_STUB_DUMP") && img->has_dynlib) {
        for (unsigned i = 0; i < 4096; i++) {
            char lib[64], nid_text[64];
            uint64_t nid = 0;
            if (p2_dynlib_describe_import(&img->dynlib, i, lib, sizeof(lib), &nid, nid_text,
                                          sizeof(nid_text)) != 0)
                break;
            /* The numeric NID is what an HLE table is keyed on; the 11-character text
             * is only the guest's own symbol id, so print both and never derive one
             * from the other by hand. */
            gate_log("[stub] %u %s %s 0x%016llx\n", i, lib, nid_text,
                     (unsigned long long)nid);
        }
    }

    /* A call can also reach an import through its GOT slot rather than the stub;
     * those slots are pointed at the patched stubs so both paths self-identify. */
    if (img->has_dynlib && img->got_count) {
        static uint64_t slots[P2_MAX_GOT_LINKS];
        static uint64_t stubs[P2_MAX_GOT_LINKS];
        for (unsigned i = 0; i < img->got_count; i++) {
            slots[i] = img->got[i].slot;
            stubs[i] = img->got[i].stub;
        }
        img->got_linked = p2_dynlib_link_got(&img->dynlib, img->base, img->span, slots, stubs,
                                             img->got_count);
        gate_log("[boot] %u GOT slot(s) linked to their stubs\n", img->got_linked);

        /* Slots nobody linked still point at the guest address of a stub's
         * `push index` tail; rebase them onto the patched stub. The range is the
         * stub table itself, never the host thunk area: img->got[] also holds
         * thunks, which live beyond the image and would make the range cover most
         * of the image (sweeping that rewrites unrelated bytes). */
        uint64_t lo = g_stub_lo;
        uint64_t hi = g_stub_hi;
        unsigned rebased = p2_dynlib_rebase_lazy_got(&img->dynlib, img->base, img->span, lo, hi);
        /* Not only GOT slots hold a stub address: a lazy pointer can also sit in
         * ordinary data (the linker writes stub+6 as an absolute value and the
         * linker's own relocation for it is not one of the types the dynamic
         * table carries). Such a value is a guest address in a biased image, so
         * the guest jumps to unmapped low memory. Sweep the image for them. */
        unsigned swept = 0;
        for (uint64_t off = 0; off + 8 <= img->span; off += 8) {
            uint64_t v;
            memcpy(&v, img->base + off, 8);
            if (v < lo || v >= hi)
                continue;
            uint64_t start = lo + ((v - lo) / 16u) * 16u;
            uint64_t host = (uint64_t)(uintptr_t)img->base + start;
            if (getenv("P2_SWEEP_LOG"))
                gate_log("[sweep] 0x%llx held 0x%llx -> stub 0x%llx\n",
                        (unsigned long long)off, (unsigned long long)v,
                        (unsigned long long)start);
            memcpy(img->base + off, &host, 8);
            swept++;
        }
        gate_log("[boot] %u lazy GOT slot(s) rebased, %u stub pointer(s) in data rebased\n",
                rebased, swept);

        /* P2_IMPORT_TRACE=<library substring>: every import the guest names in that library, with
         * the NID it carries and whether this runtime has an export for it. An import the guest
         * calls but the runtime does not implement answers 0 without a trace, so the list is the
         * evidence a missing entry needs. */
        {
            const char *want = getenv("P2_IMPORT_TRACE");
            if (want && *want) {
                unsigned seen = 0;
                char missing[512];
                size_t missing_len = 0;
                missing[0] = 0;
                const unsigned total = img->dynlib.syment
                                           ? (unsigned)(img->dynlib.symtabsz / img->dynlib.syment)
                                           : 0u;
                for (unsigned sym = 0; sym < total; sym++) {
                    char lib[64], nid_text[32];
                    uint64_t nid = 0;
                    if (p2_dynlib_describe_symbol(&img->dynlib, sym, lib, sizeof(lib), &nid,
                                                 nid_text, sizeof(nid_text)) != 0)
                        continue;
                    if (!strstr(lib, want))
                        continue;
                    seen++;
                    const p2_hle_export *e = p2_hle_lookup(lib, nid);
                    fprintf(stderr, "[import] %s 0x%016llx (%s) %s\n", lib,
                            (unsigned long long)nid, nid_text, e ? "implemented" : "MISSING");
                    if (!e && missing_len + 24u < sizeof(missing))
                        missing_len += (size_t)snprintf(missing + missing_len,
                                                        sizeof(missing) - missing_len,
                                                        " %s", nid_text);
                }
                fprintf(stderr, "[import] libraries matching \"%s\": %u import(s); missing:%s\n",
                        want, seen, missing[0] ? missing : " none");
            }
        }
        /* P2_SYM_AT=<n,n,...>: name the dynamic-symbol entry at those indices. The GOT index
         * a stub pushes is the relocation order, and this title's relocations follow the
         * symbol table for its imports, so the index names the import a guest call site
         * reaches. That is how a call to a site whose callee never runs (the mode-2 NP
         * branch) is still named: read the stub, take its push constant, print it here.
         * Read-only. */
        {
            const char *e = getenv("P2_SYM_AT");
            if (e && *e) {
                const unsigned total = img->dynlib.syment
                                           ? (unsigned)(img->dynlib.symtabsz / img->dynlib.syment)
                                           : 0u;
                const char *p = e;
                while (p && *p) {
                    char *end = NULL;
                    unsigned long idx = strtoul(p, &end, 10);
                    char lib[64], nid_text[32];
                    uint64_t nid = 0;
                    if (idx < total &&
                        p2_dynlib_describe_import(&img->dynlib, (unsigned)idx, lib, sizeof(lib),
                                                  &nid, nid_text, sizeof(nid_text)) == 0) {
                        const p2_hle_export *ex = p2_hle_lookup(lib, nid);
                        fprintf(stderr, "[sym] #%lu %s 0x%016llx (%s) %s\n", idx, lib,
                                (unsigned long long)nid, nid_text, ex ? ex->name : "UNIMPLEMENTED");
                    } else {
                        fprintf(stderr, "[sym] #%lu out of range (%u symbols)\n", idx, total);
                    }
                    p = (end && *end == ',') ? end + 1 : NULL;
                }
            }
        }
        unsigned tagged = p2_dynlib_patch_got(&img->dynlib, img->base, img->span, g_stub_area,
                                              g_stub_area_size, g_dispatcher);
        gate_log("[boot] %u GOT slot(s) given a self-identifying thunk\n", tagged);

        /* A slot for an object import is an address, so the thunk above is wrong
         * for it: the guest reads the object through the slot and would read the
         * thunk's own bytes instead. This runs after the thunk pass so a real
         * object wins, and leaves the slots the runtime has no object for as a
         * thunk (a function pointer reached through one still works) while naming
         * each one in the reloc report. */
        unsigned unresolved = 0;
        unsigned objects = p2_dynlib_apply_data_slots(&img->dynlib, img->base, img->span,
                                                     p2_hle_lookup_data, &unresolved);
        gate_log("[boot] %u data import slot(s) given their object address, %u left a thunk\n",
                 objects, unresolved);
    }

    /* The guest's C++ exceptions unwind through its own .eh_frame (the program
     * header PT_GNU_EH_FRAME names the header that locates it, 0x54e74 bytes of
     * FDEs here). The unwinder that walks those FDEs is the host's, so the table
     * has to be registered with it; the personality the FDEs name and the
     * __cxa_* entry points the guest calls are libc imports served by
     * src/runtime/modules/ehexcept.c. */
    for (uint16_t i = 0; i < img->elf.ph_count; i++) {
        const p2_segment *seg = &img->elf.segments[i];
        if (seg->type != P2_PT_GNU_EH_FRAME || seg->vaddr + 8 > img->span)
            continue;
        const uint8_t *eh_hdr = img->base + seg->vaddr;
        /* Version 1 with DW_EH_PE_pcrel|sdata4 (0x1b) is what this build uses;
         * anything else is reported rather than guessed at. */
        if (eh_hdr[0] == 1 && eh_hdr[1] == 0x1b) {
            int32_t rel;
            memcpy(&rel, eh_hdr + 4, sizeof rel);
            uint64_t eh_frame = seg->vaddr + 4 + (uint64_t)(int64_t)rel;
            p2_ehexcept_fix_personalities(img->base + eh_frame, img->span - eh_frame);
            p2_ehexcept_register(img->base + eh_frame);
            gate_log("[boot] guest .eh_frame at 0x%llx registered with the host unwinder\n",
                     (unsigned long long)eh_frame);
        } else {
            gate_log("[boot] PT_GNU_EH_FRAME is version %u encoding 0x%02x; not registered\n",
                     eh_hdr[0], eh_hdr[1]);
        }
        break;
    }

    /* P2_DUMP=0xADDR prints guest memory as it stands after patching: the way
     * to check that a call target really is what the disassembly claims. */
    /* P2_IMPORT_LOG=N raises (or lowers) how many import calls are printed. */
    p2_profile_start();

    const char *log_budget = getenv("P2_IMPORT_LOG");
    if (log_budget)
        g_import_log_budget = atoi(log_budget);

    {
        const char *stats = getenv("P2_IMPORT_STATS");
        if (stats && stats[0] && stats[0] != '0') {
            g_ip_stats_on = 1;
            atexit(p2_import_stats_dump);
        }
    }

    const char *dump = getenv("P2_DUMP");
    if (dump) {
        uint64_t at = strtoull(dump, NULL, 0);
        /* P2_DUMP=0xADDR:N dumps N bytes in 32-byte rows, which is what reading a
         * table (the constructor array, the GOT) needs. */
        unsigned long long len = 32;
        const char *colon = strchr(dump, ':');
        if (colon)
            len = strtoull(colon + 1, NULL, 0);
        for (unsigned long long done = 0; done < len && at + done + 32 <= img->span; done += 32) {
            const unsigned char *p = host_of(img, at + done);
            char line[256];
            int n = snprintf(line, sizeof(line), "[boot] guest 0x%llx:",
                             (unsigned long long)(at + done));
            for (int i = 0; i < 32 && n < (int)sizeof(line) - 4; i++)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %02x", p[i]);
            snprintf(line + n, sizeof(line) - (size_t)n, "\n");
            write_str(line);
        }
    }

    static p2_entry_params params = {1, {"/app0/eboot.bin", NULL}};
    p2_hle_set_guest_range((uint64_t)(uintptr_t)img->base,
                           (uint64_t)(uintptr_t)img->base + img->span);
    /* The stack range the HLE accepts also covers the per-thread TCB pool, so a
     * worker's fs: block is treated as guest memory like the main TCB is. */
    uint64_t guest_hi = (uint64_t)(uintptr_t)img->stack + img->stack_size;
    if (p2_guest_tcb_pool_end() > guest_hi)
        guest_hi = p2_guest_tcb_pool_end();
    p2_hle_set_stack_range((uint64_t)(uintptr_t)img->stack, guest_hi);

    void *stack_top = (uint8_t *)img->stack + img->stack_size - P2_TCB_PAD - 64;

    fprintf(stderr,
            "[boot] entry contract: entry(rdi=params{argc=1, argv[0]=\"/app0/eboot.bin\"}, "
            "rsi=exit) on an 8 MiB guest stack (top 0x%llx), FS=TCB 0x%llx\n",
            (unsigned long long)(uintptr_t)stack_top, (unsigned long long)(uintptr_t)img->tcb);

#if defined(__linux__)
    fflush(NULL);
    if (install_syscall_trap(img) != 0) {
        gate_log("[boot] seccomp unavailable (%s); syscalls will reach the host\n", strerror(errno));
    }
#endif
    if (g_timeout_seconds > 0)
        alarm((unsigned)g_timeout_seconds);

    /* One-shot fetch breakpoint on a guest function, armed only once the image is in
     * place: mprotect(PROT_NONE) on its page, and the SIGSEGV handler logs the caller
     * the guest pushed before letting execution continue. P2_CODE_PROBE=<hex guest>. */
    {
        const char *c = getenv("P2_CODE_COUNT");
        if (c && *c) {
            char probe_line[160];
            uintptr_t target = (uintptr_t)strtoull(c, NULL, 16);
            /* Both address forms are accepted, the same two P2_BREAK_GUEST accepts: the image
             * offset (0x3470cd) and the biased address every log and document prints
             * (0x403470cd). Without this the biased form had the image base added a second time,
             * the page landed at 0x80347000 where nothing is mapped, and mprotect failed with
             * ENOMEM for every protection — so the run said "NOT armed" and the missing summary
             * read as "the function never ran" (2026-12-09: 0x403470cd, 0x403467e0, 0x40178c30). */
            if (img->base && target >= (uintptr_t)img->base &&
                target < (uintptr_t)img->base + img->span)
                target -= (uintptr_t)img->base;
            uintptr_t page = (uintptr_t)(img->base + (target & ~(uintptr_t)0xfff));
            const char *m = getenv("P2_CODE_COUNT_MAX");
            if (m && *m)
                g_code_count_max = (unsigned)strtoul(m, NULL, 10);
            /* PROT_READ, not PROT_NONE: only an instruction *fetch* has to fault. Taking read
             * away made every host-side read of the page (an HLE string or table the guest
             * passes in) take the same fault, and the resume path then set TF on a host frame.
             * Measured: arming any hot page this way killed the run with exit 139 before the
             * count could be reported (2026-12-08 (kw), pages 0x40304000 and 0x40352000).
             *
             * The first protection that the kernel accepts wins: on this image the text pages
             * refuse a PROT_READ downgrade with ENOMEM while the same page takes RWX (that is
             * how P2_BREAK_GUEST writes its INT3 into it), so one fixed request left every
             * page 0x80346000/0x80347000/0x80178000 unarmed and the run reported no summary at
             * all — which read as "the function never ran" (2026-12-09). Dropping execute is
             * the whole requirement, and no-write is preferred so no host-side store to the
             * page can fault. */
            static const int prot_modes[] = {PROT_READ, PROT_READ | PROT_WRITE, PROT_WRITE, 0};
            static const char *prot_names[] = {"read", "read+write", "write", "none"};
            int arm_rc = -1;
            int arm_mode = -1;
            for (unsigned k = 0; target && k < sizeof(prot_modes) / sizeof(prot_modes[0]); k++) {
                errno = 0;
                if (mprotect((void *)page, 0x1000, prot_modes[k]) == 0) {
                    arm_rc = 0;
                    arm_mode = (int)k;
                    break;
                }
            }
            if (arm_rc == 0) {
                g_code_count_page = page;
                g_code_count_page_armed = page;
                g_code_count_target = (uintptr_t)(img->base + target);
                snprintf(probe_line, sizeof(probe_line),
                         "[gate] code count armed at guest 0x%llx (page 0x%llx, %s), max %u\n",
                         (unsigned long long)target, (unsigned long long)page,
                         arm_mode >= 0 ? prot_names[arm_mode] : "?", g_code_count_max);
                fputs(probe_line, stderr);
            } else {
                /* A page that cannot be taken away silently disables the instrument, which
                 * would read as "the guest never ran this code"; say so instead. */
                snprintf(probe_line, sizeof(probe_line),
                         "[gate] code count NOT armed: P2_CODE_COUNT=%s page 0x%llx: %s\n",
                         c, (unsigned long long)page, strerror(errno));
                fputs(probe_line, stderr);
            }
        }
    }
    p2_break_arm();
    {
        const char *c = getenv("P2_CODE_PROBE");
        if (c && *c) {
            char probe_line[160];
            uintptr_t target = (uintptr_t)strtoull(c, NULL, 16);
            /* Both address forms are accepted, the same two P2_BREAK_GUEST accepts: the image
             * offset (0x3470cd) and the biased address every log and document prints
             * (0x403470cd). Without this the biased form had the image base added a second time,
             * the page landed at 0x80347000 where nothing is mapped, and mprotect failed with
             * ENOMEM for every protection — so the run said "NOT armed" and the missing summary
             * read as "the function never ran" (2026-12-09: 0x403470cd, 0x403467e0, 0x40178c30). */
            if (img->base && target >= (uintptr_t)img->base &&
                target < (uintptr_t)img->base + img->span)
                target -= (uintptr_t)img->base;
            uintptr_t page = (uintptr_t)(img->base + (target & ~(uintptr_t)0xfff));
            if (target && mprotect((void *)page, 0x1000, PROT_READ) == 0) {
                g_code_probe_page = page;
                snprintf(probe_line, sizeof(probe_line),
                         "[gate] code probe armed at guest 0x%llx (page 0x%llx)\n",
                         (unsigned long long)target, (unsigned long long)page);
                fputs(probe_line, stderr);
            } else {
                /* A page that cannot be protected used to fall through in silence, which
                 * reads exactly like "the guest never ran this code". Say so instead. */
                snprintf(probe_line, sizeof(probe_line),
                         "[gate] code probe NOT armed: P2_CODE_PROBE=%s page 0x%llx: %s\n",
                         c, (unsigned long long)page, strerror(errno));
                fputs(probe_line, stderr);
            }
        }
    }

    fprintf(stderr,
            "[boot] calling entry point guest 0x%llx (host 0x%llx; container layout: file = guest + 0x%llx, %s; %u relocation(s) applied) ...\n",
            (unsigned long long)img->entry, (unsigned long long)(uintptr_t)(img->base + img->entry),
            (unsigned long long)img->image_base, img->layout, img->relocs);
    fflush(NULL);

    /* The guest's stack-protector guard. The image's `__stack_chk_guard` slot at
     * guest 0xc51620 holds a pointer to the guard the game's own CRT initialised;
     * every function compares that guard with the copy it pushed on entry, and the
     * copy comes from fs:0x28. The TCB this port maps starts zeroed, so the two
     * disagreed and the guest called __stack_chk_fail() the first time it created a
     * thread (2026-12-05). Copying the guard into the TCB makes both reads agree. */
    if (img->base) {
        uint64_t *guard_slot = (uint64_t *)(void *)(img->base + 0xc51620u);
        if (p2_hle_guest_pointer((uint64_t)(uintptr_t)guard_slot, 8) &&
            p2_hle_guest_pointer(*guard_slot, 8)) {
            uint64_t guard = *(const uint64_t *)(uintptr_t)*guard_slot;
            *(uint64_t *)(void *)((uint8_t *)img->tcb + 0x28) = guard;
            g_stack_guard = guard;
            gate_log("[boot] stack guard 0x%llx copied into the TCB at fs:0x28\n",
                    (unsigned long long)guard);
        }
    }

    p2_guest_fs_enter((uint64_t)(uintptr_t)img->tcb);
    g_guest_exit_jump_ready = 1;
    if (sigsetjmp(g_guest_jump, 1) == 0) {
        enter_on_stack((void *)(uintptr_t)(img->base + img->entry), &params,
                       (void *)(uintptr_t)guest_exit, stack_top);
    } else {
        /* The guest called exit()/abort()/_exit(); the import handler asked the
         * harness to stop rather than return into a process that asked to die. */
        g_guest_exit_jump_ready = 0;
        restore_host_fs();
        fprintf(stderr,
                "\n[boot] the guest exited with status %d after %d import call(s) and %d trapped "
                "syscall(s)\n",
                p2_runtime_exit_status(), g_imports_seen, g_syscalls_seen);
        report_hle_stats();
        p2_audio_out_shutdown();
        p2_pad_summary();
        p2_runtime_atexit_run();
        _exit(0);
    }
    g_guest_exit_jump_ready = 0;

    /* Reaching here means the entry returned instead of calling the exit
     * callback; FS is still the guest's, so restore ours before reporting. */
    restore_host_fs();
    gate_log("\n[boot] entry returned after %d import call(s) and %d trapped syscall(s)\n",
            g_imports_seen, g_syscalls_seen);
    report_hle_stats();
}
