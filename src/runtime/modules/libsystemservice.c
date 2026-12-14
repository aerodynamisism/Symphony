/* libSceSystemService: the platform services the engine initialises beside the
 * display.
 *
 * Measured: `sceSystemServiceGetDisplaySafeAreaInfo(out)` from guest 0x39dccd, a
 * single call during start-up, NID 0xD67DFBAB506F7396. That NID is the
 * correction this file exists to record: it was first registered here as
 * 0x7D9A38F2E9FB2CAE, which the references (shadPS4 systemservice.cpp,
 * `fZo48un7LK4` vs `1n37q1Bvc5Y`) name sceSystemServiceParamGetInt - a different
 * export. With the wrong pair registered the guest's call kept falling through
 * to the unimplemented-import path, so `*out` was never written while the run
 * reported the export as implemented (docs/BOOTLOG.md). The structure it fills
 * starts with a float ratio (OrbisSystemServiceDisplaySafeAreaInfo.ratio, the
 * share of the screen the system leaves usable); this runtime presents to a
 * whole surface with no overscan, so 1.0 is the true value here rather than a
 * made-up one. sceSystemServiceParamGetInt itself is not registered: the guest
 * has not called it, and inventing a parameter table would be a guess.
 */
#include "runtime/modules.h"
#include "boot/boot.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t h_get_display_safe_area_info(uint64_t info, uint64_t b, uint64_t c, uint64_t d,
                                             uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!info || !p2_hle_guest_writable(info, sizeof(float)))
        return (uint64_t)0x80250001ull; /* ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER */
    *(float *)(uintptr_t)info = 1.0f;
    return 0;
}

/* sceSystemServiceGetStatus(SceSystemServiceStatus *status), NID 0xACFA3AB55F03F5B3
 * (index 193 in the guest's stub table, short name `rPo6tV8D9bM`).
 *
 * Measured 2026-12-07 (dx): the app driver calls it from guest `0x4039df2c` with the
 * caller's whole status record as the out pointer, and then uses two of its fields.
 * The first int at +0 is the bound of the pending-event drain loop at `0x4039df8c`
 * (`inc %r13d; cmp -0xb8(%rbp),%r13d; jl 0x4039df90`), whose body is
 * `sceSystemServiceReceiveEvent(&event)` plus the dispatch of `event.eventType`
 * (`0x10000002` = session invitation, `0x10000005` = display safe-area update) to the
 * engine's listeners. Byte +5 (`is_in_background_execution`) picks the display mode
 * the driver then sets: nonzero -> 3, zero -> 1.
 *
 * This export was **unimplemented**, so it answered 0 and never wrote the record: the
 * loop bound was whatever the caller's frame happened to hold. When it held a positive
 * value the guest spun `sceSystemServiceReceiveEvent` 48.6 M times in 15 s with a stale
 * event struct and never submitted frame 2 - the 0.1/s collapse of (dw), which is one
 * run in three precisely because the value is stale stack, not guest state.
 *
 * The record is written as the reference layout names it (`event_num`, then the five
 * state bytes at +4..+8): no system event exists in this runtime yet, so `event_num` is
 * 0; the application is the foreground app on a plain window, so it is not overlaid, not
 * in background execution, not live-streaming and not out of a VR play area, while the
 * CPU is in its normal mode. The first eight bytes are written, which is every byte of
 * the record the guest's own code reads; byte +8 (`is_out_of_vr_play_area`) is left
 * alone because the caller's local is eight bytes wide as far as its own reads show, and
 * over-long HLE writes are what put the (dk) run into its canary check (dl). */
/* The system's event queue.
 *
 * `sceSystemServiceGetStatus` reports `event_num` at +0, and the app driver uses it as the
 * length of its drain loop: guest `0x4039df61` is `cmpl $0,-0xb8(%rbp); jle 0x4039e099`, so a
 * zero there means `sceSystemServiceReceiveEvent` is never called and no listener is ever told
 * about anything. shadPS4 fills the same field from its queue (`systemservice.cpp:1923`,
 * `status->event_num = g_event_queue.size()`), and the port answered 0 unconditionally because
 * it had no queue at all.
 *
 * A console delivers an event to a freshly launched title before the title has drawn a frame:
 * the display safe-area notice (`type 0x10000005`, shadPS4 `systemservice.h:98-121`), which is
 * how the app learns the ratio it keeps at `[app+0x898]` (guest handler `0x4039dfdf`). This
 * runtime has a real safe area answer already, so the same notice is queued once at the first
 * status read and delivered through the same API the console uses. No other event is invented:
 * an empty queue keeps answering `NO_EVENT`, exactly as before. */
#define P2_SYSTEM_EVENT_ON_RESUME 0x10000000
#define P2_SYSTEM_EVENT_DISPLAY_SAFE_AREA 0x10000005
#define P2_SYSTEM_EVENT_QUEUE 8
#define P2_SYSTEM_EVENT_RECORD 0x90
static pthread_mutex_t g_event_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_event_types[P2_SYSTEM_EVENT_QUEUE];
static unsigned g_event_head, g_event_tail;
static pthread_once_t g_event_seed_once = PTHREAD_ONCE_INIT;

static void system_event_seed(void)
{
    pthread_mutex_lock(&g_event_mutex);
    if (g_event_head - g_event_tail < P2_SYSTEM_EVENT_QUEUE)
        g_event_types[g_event_head++ % P2_SYSTEM_EVENT_QUEUE] = P2_SYSTEM_EVENT_DISPLAY_SAFE_AREA;
    pthread_mutex_unlock(&g_event_mutex);
}

static void system_event_push(int type)
{
    pthread_mutex_lock(&g_event_mutex);
    if (g_event_head - g_event_tail < P2_SYSTEM_EVENT_QUEUE)
        g_event_types[g_event_head++ % P2_SYSTEM_EVENT_QUEUE] = type;
    pthread_mutex_unlock(&g_event_mutex);
}

static unsigned system_event_count(void)
{
    pthread_mutex_lock(&g_event_mutex);
    const unsigned n = g_event_head - g_event_tail;
    pthread_mutex_unlock(&g_event_mutex);
    return n;
}

static int system_event_pop(void)
{
    int type = -1;
    pthread_mutex_lock(&g_event_mutex);
    if (g_event_head != g_event_tail)
        type = g_event_types[g_event_tail++ % P2_SYSTEM_EVENT_QUEUE];
    pthread_mutex_unlock(&g_event_mutex);
    return type;
}

static uint64_t h_get_status(uint64_t status, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                             uint64_t f)
{
    /* The title's frame thread is the port's stand-in for the NP manager's own thread: the state
     * callback must not run nested inside the title's NP poll (libnpmanager.c). */
    p2_np_deliver_pending();
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!status || !p2_hle_guest_writable(status, 8))
        return (uint64_t)0x80250001ull; /* ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER */
    pthread_once(&g_event_seed_once, system_event_seed);
    unsigned char *s = (unsigned char *)(uintptr_t)status;
    for (int i = 0; i < 8; i++)
        s[i] = 0;
    s[6] = 1; /* is_cpu_mode7_cpu_normal */
    /* `event_num` at +0: the number of events the driver may drain this frame. */
    const unsigned queued = system_event_count();
    memcpy(s, &queued, sizeof(queued));
    /* Byte +5 is `is_in_background_execution`, and it is the input of the app driver's state
     * machine, not a decoration. Disassembled at 0x4039df20 (out/disasm/load0.bin, adjust-vma
     * 0x40000000):
     *
     *   call sceSystemServiceGetStatus
     *   mov  $1, %esi
     *   mov  0x914(%rdi), %edx        ; app->state, initialised to 1 at 0x39d8bd
     *   cmpb $0, -0xb3(%rbp)          ; status +5
     *   je   ..                       ; zero -> esi stays 1
     *   mov  $3, %esi                 ; nonzero -> esi = 3
     *   cmp  %edx, %esi
     *   je   skip                     ; equal -> no transition
     *   mov  %esi, 0x914(%rdi)        ; app->state = esi
     *   call *0x3d8(%rax)             ; the virtual AppStateChanged(0x4017a180)
     *
     * With +5 always zero and app->state starting at 1, esi == edx on every frame, so the call is
     * skipped for the whole run: that is the measured 0 hits, and it is why nothing downstream of
     * the state change (asset streaming included) ever starts. The console does not report a
     * freshly launched app as foreground-only: while its splash and system UI are still up the app
     * is in background execution, so the first status the driver reads has +5 set and the state
     * machine takes its 1 -> 3 transition, then 3 -> 1 once the app is foreground. This runtime has
     * no system UI to wait for, so the first read reports background execution and every later read
     * reports foreground: the same pair of transitions the console produces, from the guest's own
     * call. */
    {
        static unsigned long reads;
        static double first_ms = -1.0;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const double now = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
        if (first_ms < 0.0)
            first_ms = now;
        /* A window, not one call: the driver polls this once per frame, and an earlier caller
         * during startup would otherwise consume the single background read before the loop
         * that tests it ever runs. 400 ms covers several frames of the loop at any rate it has
         * been measured at, and then the app is foreground for the rest of the run. */
        /* P2_GPU_STATE_TOGGLE=<ms>: alternate the background byte every <ms> so the driver's
         * transition actually fires repeatedly; a run without the variable keeps the 400 ms
         * launch window. This is a probe for "does the callback run and does anything follow",
         * not a behaviour of the port. */
        static double toggle_ms = -2.0;
        if (toggle_ms < -1.0) {
            const char *v = getenv("P2_GPU_STATE_TOGGLE");
            toggle_ms = (v && v[0]) ? strtod(v, NULL) : -1.0;
        }
        /* Default timing: the app runs foreground first (so its frame loop and state 1 are live),
         * then the system briefly reports background execution and foreground again, which is the
         * 1 -> 3 -> 1 pair that calls AppStateChanged(1) -- the only path to the producer. Reporting
         * background *first* put the app into state 3 before it had started doing anything, and the
         * driver then stopped polling: measured, six GetStatus reads in the first 16 ms and no
         * transition pair that ends in state 1. */
        const double since = now - first_ms;
        const int background =
            toggle_ms > 0.0
                ? ((unsigned long)(since / toggle_ms) & 1ul) != 0ul
                : (since >= 1200.0 && since < 1600.0);
        if (background)
            s[5] = 1;
        /* The system tells a title when it comes back to the foreground: leave the background
         * window and queue `OnResume` (0x10000000, shadPS4 `systemservice.h:100`). This is the
         * same transition the console produces when its UI closes over a running title, and it is
         * the only event in this title's traffic that is both real and tied to a moment the port
         * owns. */
        {
            static int was_background;
            if (background)
                was_background = 1;
            else if (was_background) {
                was_background = 0;
                system_event_push(P2_SYSTEM_EVENT_ON_RESUME);
            }
        }
        reads++;
        /* The poster object's +0x19 is set at the entry of its message handler (0x402fb30d) and
         * cleared at the exit of the path that owns it (0x402fa70a), so a once-per-five-seconds
         * sample cannot tell "never entered" from "not entered right now". This polls it on every
         * GetStatus call (~600/s) and reports the count of non-zero sightings, which is the
         * difference between the two. */
        {
            extern uintptr_t p2_probe_producer_object(void);
            static unsigned long poster_seen, poster_nonzero, poster_max;
            static int poll_on = -1;
            if (poll_on < 0) {
                const char *e = getenv("P2_POSTER_POLL");
                poll_on = (e && e[0] && e[0] != '0') ? 1 : 0;
            }
            const uintptr_t pobj = poll_on ? p2_probe_producer_object() : 0;
            if (pobj) {
                const unsigned char pb = ((const unsigned char *)pobj)[0x19];
                poster_seen++;
                if (pb) {
                    poster_nonzero++;
                    if (pb > poster_max)
                        poster_max = pb;
                }
            }
            if (poll_on && (reads % 2000ul) == 0ul)
                fprintf(stderr,
                        "[poster] +0x19 sampled %lu time(s), non-zero %lu time(s), max %lu\n",
                        poster_seen, poster_nonzero, poster_max);
        }
        if (reads <= 6ul)
            fprintf(stderr, "[hle] sceSystemServiceGetStatus #%lu -> +5=%d (%.0f ms) event_num=%u\n",
                    reads, s[5], now - first_ms, queued);
        /* Whether the driver keeps polling at all, and whether it ever saw the transition pair:
         * a helper that asks once and then stops is the difference between an app that is busy and
         * an app that suspended itself. */
        static double last_report = -1.0;
        static unsigned long transitions;
        static int last5 = -1;
        if (s[5] != last5) {
            if (last5 >= 0)
                transitions++;
            last5 = s[5];
        }
        if (last_report < 0.0)
            last_report = now;
        if (now - last_report >= 5000.0) {
            extern uintptr_t p2_probe_producer_object(void);
            const uintptr_t obj = p2_probe_producer_object();
            if (obj) {
                const uintptr_t vt = *(const uintptr_t *)obj;
                fprintf(stderr, "[probe] poster object vtable 0x%llx:", (unsigned long long)vt);
                for (int i = 0; i < 96; i++)
                    fprintf(stderr, " %llx",
                            (unsigned long long)((const uintptr_t *)vt)[i]);
                fprintf(stderr, "\n");
            }
            if (obj) {
                const uintptr_t vt2 = *(const uintptr_t *)(obj + 8);
                fprintf(stderr, "[probe] poster secondary vtable 0x%llx:",
                        (unsigned long long)vt2);
                for (int i = 0; i < 40; i++)
                    fprintf(stderr, " %llx", (unsigned long long)((const uintptr_t *)vt2)[i]);
                fprintf(stderr, "\n");
            }
            fprintf(stderr,
                    "[hle] sceSystemServiceGetStatus: %lu read(s) so far, %lu transition(s), "
                    "%.0f ms in; producer object 0x%llx, poster byte +0x19 = %d\n",
                    reads, transitions, now - first_ms, (unsigned long long)obj,
                    obj ? (int)((const unsigned char *)obj)[0x19] : -1);
            last_report = now;
        }
    }
    return 0;
}

/* sceSystemServiceParamGetInt(SceSystemServiceParamId paramId, int *value).
 * Measured: param 1 (the console language, OrbisSystemServiceParamId::Lang in the
 * references) from guest 0x39cc0c, out-pointer on the guest stack. The answer is
 * 1, American English, which is the locale this dump ships (game_data has
 * locales/EN-US and no other; docs/GAME_FILES.md). Other ids are not answered:
 * this runtime has no system settings to report, and a made-up date format or
 * parental level would be a guess, so they take the parameter error. */
#define P2_SYSTEM_LANG_ENGLISH_US 1
static uint64_t h_param_get_int(uint64_t param_id, uint64_t value, uint64_t c, uint64_t d,
                                uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!value || !p2_hle_guest_writable(value, sizeof(int)))
        return (uint64_t)0x80250001ull; /* ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER */
    /* Which ids the guest asks for, printed once per id: every id but the language used to take the
     * parameter error, and "the guest never asks" and "the answer is missing" are told apart by this
     * line alone (measured 2026-12-13 (lz)). */
    {
        static uint32_t seen_ids[12];
        static unsigned seen_n, told_n;
        unsigned i = 0;
        for (; i < seen_n; i++)
            if (seen_ids[i] == (uint32_t)param_id)
                break;
        if (i == seen_n && seen_n < 12u) {
            seen_ids[seen_n++] = (uint32_t)param_id;
            if (told_n++ < 12u)
                fprintf(stderr, "[hle] sceSystemServiceParamGetInt(id %u) from guest 0x%llx\n",
                        (unsigned)param_id, (unsigned long long)p2_guest_active_caller());
        }
    }
    if (param_id != 1)
        return (uint64_t)0x80250001ull;
    *(int *)(uintptr_t)value = P2_SYSTEM_LANG_ENGLISH_US;
    return 0;
}

/* sceSystemServiceHideSplashScreen(void), NID 0x568E55F0A0300A69 (symbol id
 * `Vo5V8KAwCmk`). Measured: one call, from guest `0x39d8cc`, which is the first
 * statement of the app driver's `Run` (`0x39d8b0`: `mov [app+0x914],1; call`).
 *
 * The export asks the system to take down the boot splash it draws before the
 * title is ready. This port has no system splash to take down: the window shows
 * the guest's own presented buffer, so there is nothing left on screen once the
 * call returns and succeeding without drawing anything is what the API means.
 * That makes 0 the truthful answer here rather than a placeholder: a failure code
 * would tell the engine the splash is still up, which is false. */
static uint64_t h_hide_splash_screen(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                     uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;
}

/* sceSystemServiceReceiveEvent(OrbisSystemServiceEvent *event), NID 0xEB9E8B3104AB83A5
 * (fpPS4 ps4libdoc, the same pair shadPS4 registers).
 *
 * Measured 2026-12-07 (dw)/(dx): this is the body of the app driver's pending-event
 * drain at guest 0x4039df90, and it was **unimplemented** - it answered 0, which is
 * the API's "an event was delivered", without writing the caller's record. The guest
 * then dispatched `event.eventType` from whatever its stack held. The reference
 * (shadPS4 systemservice.cpp, `sceSystemServiceReceiveEvent`) takes the record, and
 * with an empty queue answers ORBIS_SYSTEM_SERVICE_ERROR_NO_EVENT and writes nothing.
 *
 * That is the truthful answer on this port: there is no system overlay, no resume or
 * suspend, no display safe-area change and no invitation, so no event can ever be
 * queued. The record is written only when an event is delivered, which is also why
 * the pointer is validated first - a null record is the reference's PARAMETER error. */
#define P2_SYSTEM_ERROR_PARAMETER 0x80A10003ull
#define P2_SYSTEM_ERROR_NO_EVENT 0x80A10004ull
static uint64_t h_receive_event(uint64_t event, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    /* The title's notification thread calls this at its own rate (measured 48.6 M times in 15 s once
     * the queue was drained) and is the port's closest match to the system's own notification thread.
     * A pending NP state change is delivered here as well as from the frame-thread status read, so a
     * title whose frame thread is busy or gated still hears it. Delivery only happens on a change and
     * the delivery itself is not nested inside the title's NP poll (libnpmanager.c). */
    p2_np_deliver_pending();
    if (!event || !p2_hle_guest_writable(event, sizeof(int)))
        return P2_SYSTEM_ERROR_PARAMETER;
    const int type = system_event_pop();
    if (type < 0)
        return P2_SYSTEM_ERROR_NO_EVENT;
    /* The record is the type at +0 and the type's own payload after it. The guest reads the
     * payload of the two types it handles from the API instead (safe area at `0x4039dfe6`), and
     * every other type only reaches the listener fan-out, so the bytes after the type are zeroed
     * as far as the caller's record is writable. */
    const size_t whole = p2_hle_guest_writable(event, P2_SYSTEM_EVENT_RECORD) ? P2_SYSTEM_EVENT_RECORD
                                                                             : sizeof(int);
    memset((void *)(uintptr_t)event, 0, whole);
    memcpy((void *)(uintptr_t)event, &type, sizeof(type));
    fprintf(stderr, "[hle] sceSystemServiceReceiveEvent -> type 0x%x delivered\n", type);
    return 0;
}

/* sceSystemServiceShowDisplaySafeAreaSettings(void), NID 0xB4F7D0536A43E3F3 (symbol id
 * `tPfQU2pD4-M`) - the only libSceSystemService import this image names that the port answered
 * through the unimplemented-import path, and `docs/MODULES.md` recorded it as such. The call asks
 * the system to draw its safe-area settings screen; this port has no system overlay (see
 * `sceSystemServiceReceiveEvent` above: no overlay, no resume, no invitation can ever be queued),
 * so there is nothing to show and 0 is the API's own "done" answer rather than a placeholder. A
 * failure code would tell the engine a settings screen is up when none is. It takes no arguments
 * and touches no guest memory. */
static uint64_t h_show_safe_area_settings(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                          uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;
}

const p2_hle_export p2_hle_systemservice[] = {
    {"libSceSystemService", 0xEB9E8B3104AB83A5ull, "sceSystemServiceReceiveEvent",
     h_receive_event},
    {"libSceSystemService", 0x568E55F0A0300A69ull, "sceSystemServiceHideSplashScreen",
     h_hide_splash_screen},
    {"libSceSystemService", 0xD67DFBAB506F7396ull, "sceSystemServiceGetDisplaySafeAreaInfo",
     h_get_display_safe_area_info},
    {"libSceSystemService", 0x7D9A38F2E9FB2CAEull, "sceSystemServiceParamGetInt",
     h_param_get_int},
    {"libSceSystemService", 0xACFA3AB55F03F5B3ull, "sceSystemServiceGetStatus", h_get_status},
    {"libSceSystemService", 0xB4F7D0536A43E3F3ull, "sceSystemServiceShowDisplaySafeAreaSettings",
     h_show_safe_area_settings},

    {NULL, 0, NULL, NULL},
};
