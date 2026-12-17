/* libScePad: the controller surface the engine reads its player input from.
 *
 * The game imports eight exports of this library (the stub table, docs/MODULES.md):
 * Init, Open, Close, ReadState, GetControllerInformation, SetVibration,
 * SetLightBar and ResetLightBar. This port has no DualShock 4, so the pad is the
 * host keyboard: on Linux a reader thread watches /dev/input/event* devices and
 * keeps a key table, and ReadState builds the guest's OrbisPadData from it. The
 * mapping is one data table, documented in docs/MODULES.md and pinned by
 * tests/test_pad.c. Where no keyboard can be opened (no permission, or not
 * Linux), the pad reports itself disconnected instead of inventing input.
 *
 * evdev is used rather than a raw terminal because sticks need key *releases*:
 * a terminal in raw mode reports presses only, so a direction would stick on
 * forever once pressed. /dev/input/event* reports both directions of every key.
 *
 * Every field offset is the public OrbisPadData / OrbisPadControllerInformation
 * layout (libpad.h), checked with static asserts, because a wrong offset would
 * put buttons in the stick bytes and the guest would read aim from padding.
 * What is *not* assumed: motion and touch. This runtime has no source for them,
 * so those fields stay zero, the orientation stays the at-rest identity
 * quaternion, and the touch count stays 0.
 */
#include "runtime/modules.h"
#include "runtime/modules/libpad.h"
#include "runtime/modules/libmsgdialog.h"

#include <SDL3/SDL.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/input.h>
#define P2_PAD_HAS_EVDEV 1
#endif

/* orientation (4 floats), acceleration (3) and angular velocity (3) sit between
 * the analog buttons and the touch data. */
typedef char p2_pad_layout_touch[P2_PAD_OFF_ORIENTATION + sizeof(float) * 10 ==
                                 P2_PAD_OFF_TOUCHNUM ? 1 : -1];
typedef char p2_pad_layout_time[P2_PAD_OFF_TIMESTAMP ==
                                P2_PAD_OFF_CONNECTED + 8 ? 1 : -1];

/* Error values from the library's own error header (shadPS4 pad_errors.h). */
#define P2_PAD_ERROR_INVALID_ARG 0x80920001ull
#define P2_PAD_ERROR_INVALID_HANDLE 0x80920003ull
#define P2_PAD_ERROR_NOT_INITIALIZED 0x80920005ull
#define P2_PAD_ERROR_NO_HANDLE 0x80920008ull

/* ---- keyboard state -------------------------------------------------------- */

static const struct {
    int slot;
    uint32_t button; /* 0 when the key drives a stick instead */
} kKeyButtons[] = {
    {P2_K_UP, P2_PAD_BTN_UP},         {P2_K_DOWN, P2_PAD_BTN_DOWN},
    {P2_K_LEFT, P2_PAD_BTN_LEFT},     {P2_K_RIGHT, P2_PAD_BTN_RIGHT},
    {P2_K_CROSS, P2_PAD_BTN_CROSS},   {P2_K_OPTIONS, P2_PAD_BTN_OPTIONS},
    {P2_K_SQUARE, P2_PAD_BTN_SQUARE}, {P2_K_TRIANGLE, P2_PAD_BTN_TRIANGLE},
    {P2_K_L1, P2_PAD_BTN_L1},         {P2_K_R1, P2_PAD_BTN_R1},
    {P2_K_L2, P2_PAD_BTN_L2},         {P2_K_R2, P2_PAD_BTN_R2},
    {P2_K_L3, P2_PAD_BTN_L3},         {P2_K_R3, P2_PAD_BTN_R3},
};

/* One host absolute axis, as the device reported it. `min == max` means the node
 * lists the axis but does not expose it (this host's Switch controller reports
 * ABS_Y that way), and such an axis is centre rather than an extreme. */
typedef struct {
    int present;
    int value;
    int min;
    int max;
} p2_pad_axis;

static struct {
    pthread_mutex_t lock;
    pthread_t reader;
    pthread_t sdl_reader;
    int reader_started;
    int sdl_started;
    volatile int reader_stop;
    unsigned char keys[P2_K_COUNT];
    int connected;
    int keyboard_connected;
    int gamepad_connected;
    int init_done;
    uint64_t handle_seq;
    unsigned char opened[4]; /* per handle slot: a handle the guest may use */
    /* The gamepad, when the host has one: real button bits and real stick axes
     * read from an evdev node, not from the keyboard map below. */
    int gamepad;
    char gamepad_name[128];
    unsigned short vendor, product;
    uint32_t gp_buttons;
    p2_pad_axis gp_lx, gp_ly, gp_rx, gp_ry;
    int gp_lt, gp_rt; /* SDL3 trigger axes, 0..32767 */
    /* Read accounting: whether the guest polls the pad at all, and whether what it reads ever
     * changes, is the difference between "input works" and "the guest never asks". */
    unsigned long reads;
    unsigned long mask_changes;
    uint32_t last_mask;
    /* When the guest polls: the first read's time, the previous read's time and the largest gap
     * seen between two reads. A guest that polls every frame and one that stops after the load
     * are told apart by these three numbers, not by the read count alone (measured (kk)). */
    uint64_t read_first_us;
    uint64_t read_last_us;
    uint64_t read_max_gap_us;
} g_pad = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* Called from the runner's exit paths beside p2_audio_out_shutdown(): the guest's read count and
 * the number of times the button mask changed are printed once, so a run either shows a guest that
 * polls the pad or one that does not. */
static int pad_connected_locked(void);
static uint64_t pad_now_us(void);

void p2_pad_summary(void)
{
    pthread_mutex_lock(&g_pad.lock);
    unsigned long reads = g_pad.reads;
    unsigned long changes = g_pad.mask_changes;
    uint32_t mask = g_pad.last_mask;
    uint64_t first_us = g_pad.read_first_us;
    uint64_t last_us = g_pad.read_last_us;
    uint64_t max_gap_us = g_pad.read_max_gap_us;
    int connected = pad_connected_locked();
    int gamepad = g_pad.gamepad;
    char name[128];
    snprintf(name, sizeof name, "%s", g_pad.gamepad_name);
    int opened = g_pad.opened[0] || g_pad.opened[1] || g_pad.opened[2] || g_pad.opened[3];
    pthread_mutex_unlock(&g_pad.lock);
    if (!g_pad.init_done && !reads)
        return;
    fprintf(stderr,
            "[hle] libScePad: %lu read(s), %lu button-mask change(s), last mask 0x%04x, handle %s, "
            "device %s%s%s\n",
            reads, changes, mask & 0xFFFFu, opened ? "open" : "none",
            gamepad ? name : "keyboard", connected ? "" : " (disconnected)",
            gamepad ? "" : "");
    /* The cadence, so "the guest stopped polling" is a measurement and not an inference from a
     * total: reads/s over the whole span between the first and the last read, and the longest
     * silence in between. */
    if (reads && last_us > first_us) {
        const double span_s = (double)(last_us - first_us) / 1e6;
        fprintf(stderr,
                "[hle] libScePad: reads from %.3f s to %.3f s (%.1f/s overall), longest gap "
                "%.0f ms\n",
                (double)first_us / 1e6, (double)last_us / 1e6,
                span_s > 0.0 ? (double)(reads - 1) / span_s : 0.0,
                (double)max_gap_us / 1000.0);
    }
}

/* A trigger reads as pressed once it is a quarter of the way in: the analogue
 * byte keeps the whole travel, the button bit only needs to mean "pulled". */
#define P2_PAD_TRIGGER_CLICK 8192

void p2_pad_test_set_key(int slot, int pressed)
{
    if (slot < 0 || slot >= P2_K_COUNT)
        return;
    pthread_mutex_lock(&g_pad.lock);
    g_pad.keys[slot] = pressed ? 1 : 0;
    pthread_mutex_unlock(&g_pad.lock);
}

uint8_t p2_pad_axis_to_byte(int raw, int min, int max)
{
    if (max <= min)
        return 128; /* the node lists the axis but does not expose it */
    int span = max - min;
    int centre = min + span / 2;
    int dead = span / 16; /* 1/16 of the travel: a resting stick reads exactly centre */
    int v = raw - centre;
    if (v > -dead && v < dead)
        return 128;
    if (v > 0) {
        /* The travel above centre is rescaled onto 128..255. */
        int live = max - centre - dead;
        if (live <= 0)
            return 255;
        int scaled = (v - dead) * 127 / live;
        if (scaled > 127)
            scaled = 127;
        return (uint8_t)(128 + scaled);
    }
    /* The travel below centre is rescaled onto 0..128. The two sides get their own
     * denominators because a 0..255 device has 127 steps below its centre and 128
     * above it; one shared denominator left full-left at 1 instead of 0. */
    int live = centre - min - dead;
    if (live <= 0)
        return 0;
    int scaled = (-v - dead) * 128 / live;
    if (scaled > 128)
        scaled = 128;
    return (uint8_t)(128 - scaled);
}

uint8_t p2_pad_trigger_to_byte(int value)
{
    if (value <= 0)
        return 0;
    if (value >= 32767)
        return 255;
    return (uint8_t)((value * 255 + 16383) / 32767);
}

void p2_pad_test_set_gamepad(uint32_t buttons, int lx, int ly, int rx, int ry, int lt, int rt)
{
    pthread_mutex_lock(&g_pad.lock);
    g_pad.gamepad = 1;
    g_pad.gp_buttons = buttons;
    g_pad.gp_lx = (p2_pad_axis){1, lx, -32768, 32767};
    g_pad.gp_ly = (p2_pad_axis){1, ly, -32768, 32767};
    g_pad.gp_rx = (p2_pad_axis){1, rx, -32768, 32767};
    g_pad.gp_ry = (p2_pad_axis){1, ry, -32768, 32767};
    g_pad.gp_lt = lt;
    g_pad.gp_rt = rt;
    pthread_mutex_unlock(&g_pad.lock);
}

static int handle_is_open(uint64_t handle)
{
    return handle >= 1 && handle <= sizeof(g_pad.opened) && g_pad.opened[handle - 1];
}

/* A pad is present when any source can supply it: the evdev keyboard reader, the SDL3
 * gamepad reader, or a scripted overlay. The two reader threads used to write the one
 * `connected` flag directly, so the SDL reader could open a gamepad and then the evdev
 * reader (finding no keyboard) overwrote it with 0; on a host with no readable keyboard
 * a scripted run likewise reported connected=0 while carrying buttons. Called with the
 * lock held. */
/* `P2_PAD_SCRIPT_ONLY=1`: a scripted run ignores the host keyboard and gamepad, so a real
 * controller used on the same machine cannot inject buttons into the guest (measured 2026-12-16
 * (pq): a host gamepad's Circle/Options opened the tutorial pause menu during a scripted run). */
static int pad_script_only(void)
{
    const char *v = getenv("P2_PAD_SCRIPT_ONLY");
    return v && v[0] && v[0] != '0';
}

static int pad_connected_locked(void)
{
    const char *script = getenv("P2_PAD_SCRIPT");
    const char *control = getenv("P2_PAD_CONTROL");
    int scripted = (script && script[0]) || (control && control[0]);
    if (g_pad.keyboard_connected || g_pad.gamepad_connected || scripted)
        return 1;
    return 0;
}

/* Builds the guest's OrbisPadData view from the current key state. Called with
 * the lock held. */
/* A scripted press that no guest read has seen yet, so the overlay can hold it instead of losing it
 * between two polls (see the script block in `p2_pad_build_data()`): set by a read, read by the
 * overlay builder. `g_pad.lock` guards both. */
/* The overlay's state machine is `p2_input_script` (`src/runtime/modules/p2input.c`), where
 * `tests/test_input_script.c` drives it with the step list and the read numbers a real run printed.
 * This file owns the parse-once flag and the lock only. */
static p2_input_script g_script_st;
static p2_input_control g_script_control; /* P2_PAD_CONTROL read offset and partial line */
static int g_script_parsed;

static void p2_pad_script_seen(uint32_t mask)
{
    p2_input_report(&g_script_st, mask);
}

/* Parse P2_PAD_SCRIPT once, anchored at the first call's clock. Caller holds the lock. */
static void p2_pad_script_ensure(void)
{
    if (g_script_parsed)
        return;
    g_script_parsed = 1;
    const char *v = getenv("P2_PAD_SCRIPT");
    const unsigned n = p2_input_parse(&g_script_st, v);
    p2_input_begin(&g_script_st, pad_now_us());
    if (n)
        fprintf(stderr, "[hle] libScePad: scripted input %u step(s), first at %u ms\n", n,
                g_script_st.steps[0].ms);
}

/* `P2_PAD_TEST_PRESS=<hex mask>` holds the given buttons down for the whole run. It exists so a run
 * can answer one question the platform cannot ask from a script: does the guest react to a press at
 * all? It is a test input, not a controller; a run that uses it says so in docs/BOOTLOG.md. */
static uint32_t p2_pad_test_mask(void)
{
    static uint32_t mask;
    static int read_done;
    if (!read_done) {
        const char *e = getenv("P2_PAD_TEST_PRESS");
        mask = (e && *e) ? (uint32_t)strtoul(e, NULL, 16) : 0u;
        read_done = 1;
    }
    return mask;
}

void p2_pad_build_data(uint8_t *data, uint64_t now_us)
{
    memset(data, 0, P2_PAD_DATA_SIZE);
    const unsigned char *k = g_pad.keys;
    uint32_t buttons = 0;
    const int script_only = pad_script_only();
    /* Centred sticks are the default when no host source is read. */
    data[P2_PAD_OFF_LSTICK + 0] = 128;
    data[P2_PAD_OFF_LSTICK + 1] = 128;
    data[P2_PAD_OFF_RSTICK + 0] = 128;
    data[P2_PAD_OFF_RSTICK + 1] = 128;
    if (!script_only) {
        for (size_t i = 0; i < sizeof(kKeyButtons) / sizeof(kKeyButtons[0]); i++)
            if (kKeyButtons[i].button && k[kKeyButtons[i].slot])
                buttons |= kKeyButtons[i].button;
        buttons |= p2_pad_test_mask();
        /* Left stick: WASD; right stick: IJKL. A DS4 stick reports up/left as 0 and
         * down/right as 255, so that is what the keyboard directions say. */
        data[P2_PAD_OFF_LSTICK + 0] = (uint8_t)(k[P2_K_D] ? 255 : k[P2_K_A] ? 0 : 128);
        data[P2_PAD_OFF_LSTICK + 1] = (uint8_t)(k[P2_K_S] ? 255 : k[P2_K_W] ? 0 : 128);
        data[P2_PAD_OFF_RSTICK + 0] = (uint8_t)(k[P2_K_L] ? 255 : k[P2_K_J] ? 0 : 128);
        data[P2_PAD_OFF_RSTICK + 1] = (uint8_t)(k[P2_K_K] ? 255 : k[P2_K_I] ? 0 : 128);
    }
    data[P2_PAD_OFF_BUTTONS + 0] = (uint8_t)(buttons & 0xffu);
    data[P2_PAD_OFF_BUTTONS + 1] = (uint8_t)((buttons >> 8) & 0xffu);
    data[P2_PAD_OFF_BUTTONS + 2] = (uint8_t)((buttons >> 16) & 0xffu);
    data[P2_PAD_OFF_BUTTONS + 3] = (uint8_t)((buttons >> 24) & 0xffu);
    /* A real gamepad overrides the keyboard for the axes and buttons it drives: its
     * own report is the truth for those, and the keyboard keeps working for the
     * axes the pad does not expose. */
    if (!script_only && g_pad.gamepad) {
        buttons |= g_pad.gp_buttons;
        data[P2_PAD_OFF_BUTTONS + 0] = (uint8_t)(buttons & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 1] = (uint8_t)((buttons >> 8) & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 2] = (uint8_t)((buttons >> 16) & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 3] = (uint8_t)((buttons >> 24) & 0xffu);
        /* SDL3 reports the d-pad as four buttons, so they are already in the mask;
         * the triggers come separately as axes and fill both the digital L2/R2
         * bits and the analogue bytes at +0x08. */
        data[P2_PAD_OFF_ANALOG + 0] = p2_pad_trigger_to_byte((int)g_pad.gp_lt);
        data[P2_PAD_OFF_ANALOG + 1] = p2_pad_trigger_to_byte((int)g_pad.gp_rt);
        if (g_pad.gp_lt >= P2_PAD_TRIGGER_CLICK)
            buttons |= P2_PAD_BTN_L2;
        if (g_pad.gp_rt >= P2_PAD_TRIGGER_CLICK)
            buttons |= P2_PAD_BTN_R2;
        data[P2_PAD_OFF_BUTTONS + 0] = (uint8_t)(buttons & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 1] = (uint8_t)((buttons >> 8) & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 2] = (uint8_t)((buttons >> 16) & 0xffu);
        data[P2_PAD_OFF_BUTTONS + 3] = (uint8_t)((buttons >> 24) & 0xffu);
        if (g_pad.gp_lx.present || g_pad.gp_ly.present) {
            if (g_pad.gp_lx.present)
                data[P2_PAD_OFF_LSTICK + 0] =
                    p2_pad_axis_to_byte(g_pad.gp_lx.value, g_pad.gp_lx.min, g_pad.gp_lx.max);
            if (g_pad.gp_ly.present)
                data[P2_PAD_OFF_LSTICK + 1] =
                    p2_pad_axis_to_byte(g_pad.gp_ly.value, g_pad.gp_ly.min, g_pad.gp_ly.max);
        }
        if (g_pad.gp_rx.present || g_pad.gp_ry.present) {
            if (g_pad.gp_rx.present)
                data[P2_PAD_OFF_RSTICK + 0] =
                    p2_pad_axis_to_byte(g_pad.gp_rx.value, g_pad.gp_rx.min, g_pad.gp_rx.max);
            if (g_pad.gp_ry.present)
                data[P2_PAD_OFF_RSTICK + 1] =
                    p2_pad_axis_to_byte(g_pad.gp_ry.value, g_pad.gp_ry.min, g_pad.gp_ry.max);
        }
    }
    /* P2_PAD_SCRIPT="ms:mask,ms:mask,...": a scripted button overlay for an unattended run,
     * with milliseconds counted from the first guest pad read. Each entry replaces the overlay
     * from its time on, so "3000:4000,3400:0" is a 400 ms Cross press. An overlay, not a
     * synthesised pad: it sets the same button bits a real report would, and a run without the
     * variable is untouched. */
    {
        if (!g_script_parsed) {
            g_script_parsed = 1;
            memset(&g_script_control, 0, sizeof(g_script_control));
            const char *v = getenv("P2_PAD_SCRIPT");
            const unsigned n = p2_input_parse(&g_script_st, v);
            p2_input_begin(&g_script_st, now_us);
            if (n)
                fprintf(stderr, "[hle] libScePad: scripted input %u step(s), first at %u ms\n", n,
                        g_script_st.steps[0].ms);
        }
        /* P2_PAD_CONTROL: appended lines from the live controller become new steps on this read. */
        {
            const char *control = getenv("P2_PAD_CONTROL");
            if (control && control[0]) {
                const unsigned added =
                    p2_input_ingest(&g_script_st, &g_script_control, control, now_us);
                if (added)
                    fprintf(stderr,
                            "[hle] libScePad: control appended %u step(s), total %u\n", added,
                            g_script_st.count);
            }
        }
        (void)p2_pad_script_ensure; /* keeps the shared helper referenced */
        if (g_script_st.count) {
            const unsigned long long elapsed_ms = p2_input_elapsed_ms(&g_script_st, now_us);
            int holding = -1;
            uint32_t overlay = p2_input_mask(&g_script_st, now_us, &holding);
            if (p2_input_changed(&g_script_st, overlay))
                fprintf(stderr, "[hle] libScePad: scripted input at %llu ms -> buttons 0x%04x\n",
                        elapsed_ms, overlay);
            if (g_script_st.axis_enabled) {
                uint8_t axes[4];
                (void)p2_input_time_axes(&g_script_st, now_us, axes);
                static uint8_t last_axes[4] = {128, 128, 128, 128};
                if (memcmp(last_axes, axes, 4) != 0) {
                    memcpy(last_axes, axes, 4);
                    fprintf(stderr,
                            "[hle] libScePad: scripted input at %llu ms -> lstick (%u,%u) rstick (%u,%u)\n",
                            elapsed_ms, axes[0], axes[1], axes[2], axes[3]);
                }
            }
            (void)holding;
            /* A press whose whole window falls between two polls is not evidence about the guest:
             * measured 2026-12-13 (kk), a 400 ms Cross step at 12000 ms was never read, because the
             * guest's next read came at 12754 ms, so a probe cannot tell "input is ignored" from
             * "input was never delivered". The earliest press whose time has come and which no read
             * has reported yet is therefore held while the script asks for no other button, and it
             * is dropped the moment a read reports it. A held mask is never reported twice. */
            if (holding >= 0) {
                static unsigned long told_hold;
                if (told_hold++ < 8u)
                    fprintf(stderr,
                            "[hle] libScePad: holding scripted buttons 0x%04x at %llu ms until a "
                            "guest read reports them\n",
                            overlay, elapsed_ms);
            }
            uint32_t b = (uint32_t)data[P2_PAD_OFF_BUTTONS] |
                         ((uint32_t)data[P2_PAD_OFF_BUTTONS + 1] << 8) |
                         ((uint32_t)data[P2_PAD_OFF_BUTTONS + 2] << 16) |
                         ((uint32_t)data[P2_PAD_OFF_BUTTONS + 3] << 24);
            b |= overlay;
            data[P2_PAD_OFF_BUTTONS + 0] = (uint8_t)(b & 0xffu);
            data[P2_PAD_OFF_BUTTONS + 1] = (uint8_t)((b >> 8) & 0xffu);
            data[P2_PAD_OFF_BUTTONS + 2] = (uint8_t)((b >> 16) & 0xffu);
            data[P2_PAD_OFF_BUTTONS + 3] = (uint8_t)((b >> 24) & 0xffu);
            /* Optional stick state `ms:mask:lx:ly[:rx:ry]`: 0 = up/left, 128 = center,
             * 255 = down/right (the same byte order as the keyboard and SDL paths). */
            uint8_t axes[4];
            if (p2_input_time_axes(&g_script_st, now_us, axes)) {
                data[P2_PAD_OFF_LSTICK + 0] = axes[0];
                data[P2_PAD_OFF_LSTICK + 1] = axes[1];
                data[P2_PAD_OFF_RSTICK + 0] = axes[2];
                data[P2_PAD_OFF_RSTICK + 1] = axes[3];
            }
        }
    }
    /* No motion source: orientation stays the at-rest identity quaternion
     * (0, 0, 0, 1) and acceleration / angular velocity stay zero. */
    float one = 1.0f;
    memcpy(data + P2_PAD_OFF_ORIENTATION + 12, &one, sizeof(one));
    {
        const int connected = pad_connected_locked();
        data[P2_PAD_OFF_CONNECTED] = connected ? 1 : 0;
        memcpy(data + P2_PAD_OFF_TIMESTAMP, &now_us, sizeof(now_us));
        data[P2_PAD_OFF_CONNECTEDCOUNT] = connected ? 1 : 0;
    }
}

static uint64_t pad_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* Read-only view of the current buttons for the system dialog: same sources as
 * p2_pad_build_data(), but it does not advance the scripted-input hold state or
 * need a guest scePadReadState. */
uint32_t p2_pad_current_buttons(void)
{
    const uint64_t now_us = pad_now_us();
    uint32_t buttons = 0;
    pthread_mutex_lock(&g_pad.lock);
    const unsigned char *k = g_pad.keys;
    if (!pad_script_only()) {
        for (size_t i = 0; i < sizeof(kKeyButtons) / sizeof(kKeyButtons[0]); i++)
            if (kKeyButtons[i].button && k[kKeyButtons[i].slot])
                buttons |= kKeyButtons[i].button;
        buttons |= p2_pad_test_mask();
        if (g_pad.gamepad) {
            buttons |= g_pad.gp_buttons;
            if (g_pad.gp_lt >= P2_PAD_TRIGGER_CLICK)
                buttons |= P2_PAD_BTN_L2;
            if (g_pad.gp_rt >= P2_PAD_TRIGGER_CLICK)
                buttons |= P2_PAD_BTN_R2;
        }
    }
    if (!g_script_parsed) {
        g_script_parsed = 1;
        const char *v = getenv("P2_PAD_SCRIPT");
        const unsigned n = p2_input_parse(&g_script_st, v);
        p2_input_begin(&g_script_st, now_us);
        if (n)
            fprintf(stderr, "[hle] libScePad: scripted input %u step(s), first at %u ms\n", n,
                    g_script_st.steps[0].ms);
    }
    if (g_script_st.count)
        buttons |= p2_input_time_mask(&g_script_st, now_us);
    pthread_mutex_unlock(&g_pad.lock);
    return buttons;
}

/* The system dialog layer owns the pad while a modal is on screen: the guest's
 * scePadReadState must not also act on the press that accepted the dialog, and a
 * button consumed that way stays hidden until it is released. */
static uint32_t g_pad_modal_swallow;

uint32_t p2_pad_modal_filter_buttons(uint32_t raw, int modal_running)
{
    if (modal_running) {
        g_pad_modal_swallow |= raw;
        return 0;
    }
    if (g_pad_modal_swallow) {
        g_pad_modal_swallow &= raw;
        raw &= ~g_pad_modal_swallow;
    }
    return raw;
}

/* ---- the Linux keyboard reader --------------------------------------------- */

#if defined(P2_PAD_HAS_EVDEV)

/* KEY_* -> key-slot table. Keys nobody mapped are ignored, which is what a
 * keyboard's media row should do. */
static int evdev_slot(unsigned code)
{
    switch (code) {
    case KEY_UP: return P2_K_UP;
    case KEY_DOWN: return P2_K_DOWN;
    case KEY_LEFT: return P2_K_LEFT;
    case KEY_RIGHT: return P2_K_RIGHT;
    case KEY_W: return P2_K_W;
    case KEY_A: return P2_K_A;
    case KEY_S: return P2_K_S;
    case KEY_D: return P2_K_D;
    case KEY_I: return P2_K_I;
    case KEY_J: return P2_K_J;
    case KEY_K: return P2_K_K;
    case KEY_L: return P2_K_L;
    case KEY_SPACE: return P2_K_CROSS;
    case KEY_ENTER:
    case KEY_KPENTER: return P2_K_OPTIONS;
    case KEY_Q: return P2_K_SQUARE;
    case KEY_E: return P2_K_TRIANGLE;
    case KEY_LEFTSHIFT: return P2_K_L1;
    case KEY_RIGHTSHIFT: return P2_K_R1;
    case KEY_LEFTCTRL: return P2_K_L2;
    case KEY_TAB: return P2_K_R2;
    case KEY_C: return P2_K_L3;
    case KEY_V: return P2_K_R3;
    default: return -1;
    }
}

#define P2_PAD_MAX_FDS 16

/* A keyboard is an event device that carries the keys the map actually uses;
 * testing two of its letter keys keeps mice and other pointer devices out. */
static int fd_is_keyboard(int fd)
{
    unsigned char keybits[(KEY_MAX + 7) / 8];
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0)
        return 0;
    return (keybits[KEY_W / 8] & (1u << (KEY_W % 8))) &&
           (keybits[KEY_Q / 8] & (1u << (KEY_Q % 8)));
}

static void *pad_reader(void *arg)
{
    (void)arg;
    int fds[P2_PAD_MAX_FDS];
    unsigned count = 0;
    for (int i = 0; i < 40 && count < P2_PAD_MAX_FDS; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (fd_is_keyboard(fd)) {
            fds[count++] = fd;
        } else {
            close(fd);
        }
    }
    pthread_mutex_lock(&g_pad.lock);
    g_pad.keyboard_connected = count > 0;
    g_pad.connected = pad_connected_locked();
    pthread_mutex_unlock(&g_pad.lock);
    if (!count) {
        fprintf(stderr, "[hle] libScePad: no keyboard under /dev/input/event* is readable; "
                        "the pad reports disconnected\n");
        return NULL;
    }
    fprintf(stderr, "[hle] libScePad: reading %u keyboard device(s)\n", count);

    struct input_event ev;
    while (!g_pad.reader_stop) {
        struct pollfd pfds[P2_PAD_MAX_FDS];
        for (unsigned i = 0; i < count; i++) {
            pfds[i].fd = fds[i];
            pfds[i].events = POLLIN;
        }
        int n = poll(pfds, (nfds_t)count, 100);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (unsigned i = 0; i < count; i++) {
            if (!(pfds[i].revents & POLLIN))
                continue;
            while (read(fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY)
                    continue;
                int slot = evdev_slot(ev.code);
                if (slot < 0)
                    continue;
                pthread_mutex_lock(&g_pad.lock);
                g_pad.keys[slot] = ev.value != 0;
                pthread_mutex_unlock(&g_pad.lock);
            }
        }
    }
    for (unsigned i = 0; i < count; i++)
        close(fds[i]);
    return NULL;
}

#else

static void *pad_reader(void *arg)
{
    (void)arg;
    /* No input source on this platform: the pad stays honest and reports no
     * device rather than a pad whose buttons never move. */
    fprintf(stderr, "[hle] libScePad: no keyboard source on this platform; "
                    "the pad reports disconnected\n");
    return NULL;
}

#endif

/* ---- the SDL3 gamepad reader ------------------------------------------------
 * Controllers arrive through SDL3 and only SDL3: it already speaks this host's
 * evdev/hidraw nodes, normalises each device's axes, and names the hardware it
 * opened, so the port does not grow a second, private input backend. Rendering
 * stays Vulkan -- SDL is initialised for gamepad and events only, so no window,
 * video driver or renderer is created (docs/ARCHITECTURE.md).
 *
 * SDL3 reports the d-pad as buttons and the sticks as Sint16 axes in
 * -32768..32767, which is exactly the range p2_pad_axis_to_byte takes; the
 * triggers are 0..32767 and get their own 0..255 byte. */
static const struct {
    SDL_GamepadButton button;
    uint32_t bit;
} kSdlButtons[] = {
    {SDL_GAMEPAD_BUTTON_SOUTH, P2_PAD_BTN_CROSS},
    {SDL_GAMEPAD_BUTTON_EAST, P2_PAD_BTN_CIRCLE},
    {SDL_GAMEPAD_BUTTON_WEST, P2_PAD_BTN_SQUARE},
    {SDL_GAMEPAD_BUTTON_NORTH, P2_PAD_BTN_TRIANGLE},
    {SDL_GAMEPAD_BUTTON_BACK, P2_PAD_BTN_OPTIONS},
    {SDL_GAMEPAD_BUTTON_START, P2_PAD_BTN_OPTIONS},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, P2_PAD_BTN_L1},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, P2_PAD_BTN_R1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK, P2_PAD_BTN_L3},
    {SDL_GAMEPAD_BUTTON_RIGHT_STICK, P2_PAD_BTN_R3},
    {SDL_GAMEPAD_BUTTON_DPAD_UP, P2_PAD_BTN_UP},
    {SDL_GAMEPAD_BUTTON_DPAD_DOWN, P2_PAD_BTN_DOWN},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, P2_PAD_BTN_LEFT},
    {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, P2_PAD_BTN_RIGHT},
};

/* Reads the pad's whole state into the shared table. Called with the lock held. */
static void pad_sdl_sample(SDL_Gamepad *pad)
{
    uint32_t bits = 0;
    for (size_t i = 0; i < sizeof(kSdlButtons) / sizeof(kSdlButtons[0]); i++)
        if (SDL_GetGamepadButton(pad, kSdlButtons[i].button))
            bits |= kSdlButtons[i].bit;
    g_pad.gp_buttons = bits;
    g_pad.gp_lx.value = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
    g_pad.gp_ly.value = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    g_pad.gp_rx.value = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
    g_pad.gp_ry.value = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    g_pad.gp_lt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
    g_pad.gp_rt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
}

static void *pad_sdl_reader(void *arg)
{
    (void)arg;
    if (!SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) {
        fprintf(stderr, "[hle] libScePad: SDL_Init(gamepad) failed: %s\n", SDL_GetError());
        return NULL;
    }
    SDL_Gamepad *pad = NULL;
    int reported_none = 0;
    while (!g_pad.reader_stop) {
        if (!pad) {
            int count = 0;
            SDL_JoystickID *ids = SDL_GetGamepads(&count);
            if (ids && count > 0)
                pad = SDL_OpenGamepad(ids[0]);
            if (ids)
                SDL_free(ids);
            if (pad) {
                const char *name = SDL_GetGamepadName(pad);
                unsigned short vid = SDL_GetGamepadVendor(pad);
                unsigned short pid = SDL_GetGamepadProduct(pad);
                pthread_mutex_lock(&g_pad.lock);
                g_pad.gamepad = 1;
                snprintf(g_pad.gamepad_name, sizeof g_pad.gamepad_name, "%s",
                         name ? name : "gamepad");
                g_pad.vendor = vid;
                g_pad.product = pid;
                g_pad.gp_lx = (p2_pad_axis){1, 0, -32768, 32767};
                g_pad.gp_ly = (p2_pad_axis){1, 0, -32768, 32767};
                g_pad.gp_rx = (p2_pad_axis){1, 0, -32768, 32767};
                g_pad.gp_ry = (p2_pad_axis){1, 0, -32768, 32767};
                pad_sdl_sample(pad);
                g_pad.gamepad_connected = 1;
                g_pad.connected = pad_connected_locked();
                pthread_mutex_unlock(&g_pad.lock);
                fprintf(stderr,
                        "[hle] libScePad: SDL3 opened \"%s\" (%04x:%04x), axes "
                        "-32768..32767, triggers 0..32767\n",
                        name ? name : "gamepad", vid, pid);
            } else if (!reported_none) {
                reported_none = 1;
                fprintf(stderr, "[hle] libScePad: SDL3 reports no gamepad on this host\n");
            }
        }
        if (pad) {
            pthread_mutex_lock(&g_pad.lock);
            pad_sdl_sample(pad);
            pthread_mutex_unlock(&g_pad.lock);
        }
        SDL_PumpEvents();
        /* P2_PAD_DUMP=1 prints, once a second, exactly the bytes scePadReadState would
         * hand the guest. It is off unless asked for, so a normal run gains no lines
         * that could be mistaken for guest input. */
        static int dump_on = -1;
        if (dump_on < 0)
            dump_on = getenv("P2_PAD_DUMP") && *getenv("P2_PAD_DUMP") ? 1 : 0;
        if (dump_on && pad) {
            static uint64_t next_dump_us;
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t us = (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_nsec / 1000ull;
            if (us >= next_dump_us) {
                next_dump_us = us + 1000000ull;
                uint8_t data[P2_PAD_DATA_SIZE];
                pthread_mutex_lock(&g_pad.lock);
                p2_pad_build_data(data, us);
                pthread_mutex_unlock(&g_pad.lock);
                uint32_t btns;
                memcpy(&btns, data + P2_PAD_OFF_BUTTONS, sizeof(btns));
                fprintf(stderr,
                        "[hle] pad state: buttons 0x%04x, L (%u,%u), R (%u,%u), L2 %u R2 %u, "
                        "connected %u\n",
                        btns, data[P2_PAD_OFF_LSTICK], data[P2_PAD_OFF_LSTICK + 1],
                        data[P2_PAD_OFF_RSTICK], data[P2_PAD_OFF_RSTICK + 1],
                        data[P2_PAD_OFF_ANALOG], data[P2_PAD_OFF_ANALOG + 1],
                        data[P2_PAD_OFF_CONNECTED]);
            }
        }
        /* 4 ms: a 60 Hz guest frame cannot see more than one sample difference, and
         * an idle loop this slow cannot compete with the render thread. */
        struct timespec pause = {.tv_sec = 0, .tv_nsec = 4000000};
        nanosleep(&pause, NULL);
    }
    if (pad)
        SDL_CloseGamepad(pad);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_EVENTS);
    return NULL;
}

static void pad_start_reader(void)
{
    if (g_pad.reader_started)
        return;
    g_pad.reader_started = 1;
    if (pthread_create(&g_pad.reader, NULL, pad_reader, NULL) == 0)
        g_pad.sdl_started = pthread_create(&g_pad.sdl_reader, NULL, pad_sdl_reader, NULL) == 0;
    if (!g_pad.sdl_started)
        fprintf(stderr, "[hle] libScePad: the SDL3 reader could not start; "
                        "gamepads will not be seen\n");
}

/* ---- the exports ----------------------------------------------------------- */

/* scePadInit(): the library-level initialisation. Takes no arguments. */
static uint64_t h_pad_init(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                           uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    pthread_mutex_lock(&g_pad.lock);
    g_pad.init_done = 1;
    pthread_mutex_unlock(&g_pad.lock);
    /* Host input starts here, not at the first scePadOpen: this is the library's own
     * initialisation, so a pad opened a frame later already has a live reading, and a
     * guest that never opens a handle still gets an honest picture of the host in the
     * flag-gated dump below. */
    pad_start_reader();
    fprintf(stderr, "[hle] scePadInit\n");
    return 0;
}

/* scePadOpen(SceUserServiceUserId userId, int32_t type, int32_t index,
 *            const ScePadOpenParam *pParam) -> handle */
static uint64_t h_pad_open(uint64_t user, uint64_t type, uint64_t index, uint64_t param, uint64_t e,
                           uint64_t f)
{
    (void)param; (void)e; (void)f;
    if (!g_pad.init_done) {
        fprintf(stderr, "[hle] scePadOpen(user %lld, type %lld, index %lld) -> 0x%llx "
                        "(scePadInit was not called)\n",
                (long long)user, (long long)type, (long long)index,
                (unsigned long long)P2_PAD_ERROR_NOT_INITIALIZED);
        return P2_PAD_ERROR_NOT_INITIALIZED;
    }
    if (type != 0 /* ORBIS_PAD_PORT_TYPE_STANDARD */) {
        fprintf(stderr, "[hle] scePadOpen(user %lld, type %lld, index %lld) -> 0x%llx "
                        "(port type is not STANDARD)\n",
                (long long)user, (long long)type, (long long)index,
                (unsigned long long)P2_PAD_ERROR_INVALID_ARG);
        return P2_PAD_ERROR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_pad.lock);
    for (size_t i = 0; i < sizeof(g_pad.opened); i++) {
        if (g_pad.opened[i])
            continue;
        g_pad.opened[i] = 1;
        g_pad.handle_seq++;
        /* The handle is the slot number, so a handle always names the slot that
         * g_pad.opened[] checks; a sequence number would stop matching after a
         * close and reopen. */
        uint64_t handle = (uint64_t)i + 1u;
        pthread_mutex_unlock(&g_pad.lock);
        pad_start_reader();
        fprintf(stderr, "[hle] scePadOpen(user %lld, type %lld, index %lld) -> handle %llu\n",
                (long long)user, (long long)type, (long long)index, (unsigned long long)handle);
        return handle;
    }
    pthread_mutex_unlock(&g_pad.lock);
    fprintf(stderr, "[hle] scePadOpen(user %lld, type %lld, index %lld) -> 0x%llx "
                    "(all four handle slots are in use)\n",
            (long long)user, (long long)type, (long long)index,
            (unsigned long long)P2_PAD_ERROR_NO_HANDLE);
    return P2_PAD_ERROR_NO_HANDLE;
}

static uint64_t h_pad_close(uint64_t handle, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                            uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_pad.lock);
    int ok = handle_is_open(handle);
    if (ok)
        g_pad.opened[handle - 1] = 0;
    pthread_mutex_unlock(&g_pad.lock);
    return ok ? 0 : P2_PAD_ERROR_INVALID_HANDLE;
}

/* scePadReadState(int32_t handle, ScePadData *data) */
static uint64_t h_pad_read_state(uint64_t handle, uint64_t data, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!data || !p2_hle_guest_writable(data, P2_PAD_DATA_SIZE))
        return P2_PAD_ERROR_INVALID_ARG;
    const int modal_running = p2_msgdialog_is_running();
    pthread_mutex_lock(&g_pad.lock);
    int ok = handle_is_open(handle);
    uint32_t raw_mask = 0;
    if (ok) {
        uint8_t *buf = (uint8_t *)(uintptr_t)data;
        p2_pad_build_data(buf, pad_now_us());
        memcpy(&raw_mask, buf, sizeof(raw_mask));
        const uint32_t guest_mask = p2_pad_modal_filter_buttons(raw_mask, modal_running);
        if (guest_mask != raw_mask) {
            memcpy(buf, &guest_mask, sizeof(guest_mask));
            static uint32_t last_consumed;
            const uint32_t consumed = raw_mask & ~guest_mask;
            if (consumed != last_consumed) {
                last_consumed = consumed;
                fprintf(stderr, "[hle] libScePad: modal dialog consumes buttons 0x%04x "
                                "(guest sees 0x%04x)\n",
                        consumed, guest_mask & 0xFFFFu);
            }
        }
        p2_pad_script_seen(raw_mask);
    }
    pthread_mutex_unlock(&g_pad.lock);
    /* What the guest itself asks for and sees: the first reads and every change of the button
     * mask after them. A run whose guest never polls the pad is told apart from one that polls
     * and ignores the result by this line alone. */
    if (ok) {
        static unsigned shown;
        uint32_t mask;
        memcpy(&mask, (const void *)(uintptr_t)data, sizeof(mask));
        const uint64_t now_us = pad_now_us();
        pthread_mutex_lock(&g_pad.lock);
        unsigned long reads = ++g_pad.reads;
        const int changed = mask != g_pad.last_mask;
        if (changed) {
            g_pad.mask_changes++;
            g_pad.last_mask = mask;
        }
        /* Read cadence, kept as the sum of the gaps a run needs to answer whether the guest still
         * polls the pad once the front end is up (the (kk) open question). */
        if (reads == 1ul || !g_pad.read_first_us)
            g_pad.read_first_us = now_us;
        else if (now_us > g_pad.read_last_us) {
            const uint64_t gap = now_us - g_pad.read_last_us;
            if (gap > g_pad.read_max_gap_us)
                g_pad.read_max_gap_us = gap;
        }
        g_pad.read_last_us = now_us;
        pthread_mutex_unlock(&g_pad.lock);
        /* Compared before `last_mask` is stored, not after: the old order stored the new mask and
         * then asked whether it differed from itself, so this line could never print a change and a
         * press appeared only in the run's summary count (measured 2026-12-13 (kk)). */
        const uint8_t *rd = (const uint8_t *)(uintptr_t)data;
        const uint8_t lx = rd[P2_PAD_OFF_LSTICK + 0], ly = rd[P2_PAD_OFF_LSTICK + 1];
        const uint8_t rx = rd[P2_PAD_OFF_RSTICK + 0], ry = rd[P2_PAD_OFF_RSTICK + 1];
        const int stick_moved = lx != 128u || ly != 128u || rx != 128u || ry != 128u;
        if (reads <= 3ul || ((changed || stick_moved) && shown < 24u)) {
            shown++;
            if (stick_moved)
                fprintf(stderr,
                        "[hle] libScePad: guest read #%lu, buttons 0x%04x, lstick (%u,%u) "
                        "rstick (%u,%u), at %.3f s\n",
                        reads, mask & 0xFFFFu, lx, ly, rx, ry, (double)now_us / 1e6);
            else
                fprintf(stderr, "[hle] libScePad: guest read #%lu, buttons 0x%04x, at %.3f s\n",
                        reads, mask & 0xFFFFu, (double)now_us / 1e6);
        }
    }
    return ok ? 0 : P2_PAD_ERROR_INVALID_HANDLE;
}

/* scePadGetControllerInformation(int32_t handle, ScePadControllerInformation *info).
 * The touchpad numbers are the DualShock 4's own (1920 x 942, density 1), the
 * values shadPS4's HLE reports for the same hardware; no touch events are ever
 * produced on top of them. */
static uint64_t h_pad_controller_information(uint64_t handle, uint64_t info, uint64_t c, uint64_t d,
                                             uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!info || !p2_hle_guest_writable(info, P2_PAD_CTRLINFO_SIZE))
        return P2_PAD_ERROR_INVALID_ARG;
    pthread_mutex_lock(&g_pad.lock);
    int ok = handle_is_open(handle);
    int connected = pad_connected_locked();
    pthread_mutex_unlock(&g_pad.lock);
    if (!ok)
        return P2_PAD_ERROR_INVALID_HANDLE;
    uint8_t *p = (uint8_t *)(uintptr_t)info;
    memset(p, 0, P2_PAD_CTRLINFO_SIZE);
    float density = 1.0f;
    memcpy(p + P2_PAD_CTRL_OFF_PIXELDENSITY, &density, sizeof(density));
    p[P2_PAD_CTRL_OFF_RESOLUTION + 0] = 1920 & 0xffu;
    p[P2_PAD_CTRL_OFF_RESOLUTION + 1] = (1920 >> 8) & 0xffu;
    p[P2_PAD_CTRL_OFF_RESOLUTION + 2] = 942 & 0xffu;
    p[P2_PAD_CTRL_OFF_RESOLUTION + 3] = (942 >> 8) & 0xffu;
    p[P2_PAD_CTRL_OFF_DEADZONE + 0] = 1;
    p[P2_PAD_CTRL_OFF_DEADZONE + 1] = 1;
    p[P2_PAD_CTRL_OFF_CONN_TYPE] = 0; /* ORBIS_PAD_CONNECTION_TYPE_LOCAL */
    p[P2_PAD_CTRL_OFF_CONN_COUNT] = connected ? 1 : 0;
    p[P2_PAD_CTRL_OFF_CONNECTED] = connected ? 1 : 0;
    /* deviceClass stays 0: OrbisPadDeviceClass::Standard. */
    return 0;
}

/* scePadSetVibration(int32_t handle, const ScePadVibrationParam *pParam): there
 * is no motor on a keyboard, so the call is accepted and does nothing; the
 * honest alternative, an error, would tell the engine its pad is broken. */
static uint64_t h_pad_set_vibration(uint64_t handle, uint64_t param, uint64_t c, uint64_t d,
                                    uint64_t e, uint64_t f)
{
    (void)param; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_pad.lock);
    int ok = handle_is_open(handle);
    pthread_mutex_unlock(&g_pad.lock);
    return ok ? 0 : P2_PAD_ERROR_INVALID_HANDLE;
}

/* scePadSetLightBar(int32_t handle, const ScePadLightBarParam *pParam) and
 * scePadResetLightBar(handle): same answer, for the same reason. */
static uint64_t h_pad_lightbar(uint64_t handle, uint64_t param, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)param; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_pad.lock);
    int ok = handle_is_open(handle);
    pthread_mutex_unlock(&g_pad.lock);
    return ok ? 0 : P2_PAD_ERROR_INVALID_HANDLE;
}

const p2_hle_export p2_hle_pad[] = {
    {"libScePad", 0x86FD65BA226BA903ull, "scePadInit", h_pad_init},
    {"libScePad", 0xC64D0071AACFDD5Eull, "scePadOpen", h_pad_open},
    {"libScePad", 0xEA77207B9FA5E50Bull, "scePadClose", h_pad_close},
    {"libScePad", 0x6277605EA41557B7ull, "scePadReadState", h_pad_read_state},
    {"libScePad", 0x8233FDFCA433A149ull, "scePadGetControllerInformation",
     h_pad_controller_information},
    {"libScePad", 0xC8556739D1B1BD96ull, "scePadSetVibration", h_pad_set_vibration},
    {"libScePad", 0x451E27A2F50410D6ull, "scePadSetLightBar", h_pad_lightbar},
    {"libScePad", 0x0EC703D62F475F5Cull, "scePadResetLightBar", h_pad_lightbar},

    {NULL, 0, NULL, NULL},
};
