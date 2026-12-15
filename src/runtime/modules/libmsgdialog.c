/* libSceMsgDialog: the system message dialog the store opens on an empty catalog,
 * and its on-screen presentation in this port.
 *
 * Measured (2026-12-15, store pass): when STORE is activated with an empty
 * OrbisMarketplaceDriver catalog, StoreStateController's update calls the guest
 * helper `0x4039f670`, which builds an OrbisMsgDialog parameter (mode 3 =
 * SYSTEM_MSG, systemMsgParam.sysMsgType = 0 = TRC_EMPTY_STORE), calls
 * `sceMsgDialogInitialize` (0x40915700) and `sceMsgDialogOpen` (0x40915710),
 * then sets the app's dialog-manager bit 1. The app's own dialog pump
 * `0x4039ec60` polls `sceMsgDialogUpdateStatus` (0x40915580); when that returns
 * FINISHED (3) it calls `sceMsgDialogGetResult` (0x40915590), terminates the
 * dialog and notifies its listeners.
 *
 * All five imports were unimplemented and answered 0, so UpdateStatus stayed
 * NONE forever, the dialog was never finished, and nothing was drawn. The state
 * model here is shadPS4 `core/libraries/system/msgdialog.cpp` (GPL-2.0, read for
 * behaviour): CommonDialog statuses NONE 0 / INITIALIZED 1 / RUNNING 2 /
 * FINISHED 3, Initialize requires CommonDialog, Open requires INITIALIZED or
 * FINISHED and copies the parameter, GetResult requires FINISHED and returns
 * {mode, result, buttonId, reserved[32]}, Terminate returns to NONE.
 *
 * Presentation: shadPS4 draws the dialog with ImGui and its system message text
 * table (`msgdialog_ui.cpp`: TRC_EMPTY_STORE -> "No product available in the
 * store."). This port has no ImGui layer, so the dialog is drawn directly into
 * the presented RGBA scanout buffer by `p2_msgdialog_draw_rgba` as a dimmed
 * screen, a centered system panel, the message text and an OK button. Because
 * there is no clickable host window on this headless port, the dialog accepts
 * itself after P2_MSGDIALOG_MS (default 6000 ms) on the UpdateStatus poll: the
 * sequence a player pressing OK produces, while keeping the dialog on screen
 * long enough to be presented and captured.
 */
#include "runtime/modules.h"
#include "runtime/modules/libmsgdialog.h"
#include "runtime/modules/libcommondialog.h"
#include "runtime/modules/libpad.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define P2_MSGDIAG_NONE 0
#define P2_MSGDIAG_INITIALIZED 1
#define P2_MSGDIAG_RUNNING 2
#define P2_MSGDIAG_FINISHED 3

#define P2_MSGDIAG_NOT_SYSTEM_INITIALIZED 0x80B80001u
#define P2_MSGDIAG_NOT_INITIALIZED 0x80B80003u
#define P2_MSGDIAG_ALREADY_INITIALIZED 0x80B80004u
#define P2_MSGDIAG_NOT_FINISHED 0x80B80005u
#define P2_MSGDIAG_INVALID_STATE 0x80B80006u
#define P2_MSGDIAG_NOT_RUNNING 0x80B8000Bu
#define P2_MSGDIAG_ARG_NULL 0x80B8000Du

#define P2_MSGDIAG_MODE_USER 1u
#define P2_MSGDIAG_MODE_PROGRESS 2u
#define P2_MSGDIAG_MODE_SYSTEM 3u
#define P2_MSGDIAG_SYSTEM_TYPE_MAX 5u

#define P2_MSGDIAG_PARAM_SIZE 0x88u
#define P2_MSGDIAG_TEXT_MAX 192u

static pthread_mutex_t g_msgdialog_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_status = P2_MSGDIAG_NONE;
static uint32_t g_mode;
static char g_text[P2_MSGDIAG_TEXT_MAX];
static uint64_t g_opened_us;
static uint64_t g_advance_us; /* test hook: simulated time since Open */
static int g_drawn_logged;
static uint32_t g_pad_prev; /* pad buttons at the previous poll, for the OK/close edge */
static int g_result_logged;

/* Test hooks (tests/dialog_test_hooks.h). */
void p2_msgdialog_reset(void);
void p2_msgdialog_advance_ms(unsigned ms);

static uint64_t msgdialog_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static unsigned msgdialog_duration_ms(void)
{
    const char *e = getenv("P2_MSGDIALOG_MS");
    if (e && *e) {
        int v = atoi(e);
        if (v >= 0 && v <= 600000)
            return (unsigned)v;
    }
    return 6000u;
}

static int read_guest_cstr(uint64_t addr, char *buf, size_t cap)
{
    buf[0] = '\0';
    if (!addr || !p2_hle_guest_pointer(addr, 1))
        return 0;
    for (size_t i = 0; i + 1 < cap; i++) {
        if (!p2_hle_guest_pointer(addr + i, 1))
            break;
        char c = *(const char *)(uintptr_t)(addr + i);
        buf[i] = c;
        if (c == '\0')
            return 1;
    }
    buf[cap - 1] = '\0';
    return 1;
}

/* shadPS4 msgdialog_ui.cpp system_message_texts (the TRC strings the system
 * layer shows for SYSTEM_MSG mode). */
static const char *system_message_text(uint32_t type)
{
    switch (type) {
    case 0: return "No product available in the store.";
    case 1: return "PSN chat restriction.";
    case 2: return "User-generated Media restriction";
    case 4: return "Camera not connected.";
    case 5: return "Warning: profile picture and name are not set";
    default: return "";
    }
}

static uint64_t h_msgdialog_initialize(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                        uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!p2_commondialog_initialized())
        return P2_MSGDIAG_NOT_SYSTEM_INITIALIZED;
    pthread_mutex_lock(&g_msgdialog_lock);
    if (g_status != P2_MSGDIAG_NONE) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_ALREADY_INITIALIZED;
    }
    g_status = P2_MSGDIAG_INITIALIZED;
    pthread_mutex_unlock(&g_msgdialog_lock);
    return 0;
}

static uint64_t h_msgdialog_open(uint64_t param, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!param || !p2_hle_guest_pointer(param, P2_MSGDIAG_PARAM_SIZE))
        return P2_MSGDIAG_ARG_NULL;
    pthread_mutex_lock(&g_msgdialog_lock);
    if (g_status != P2_MSGDIAG_INITIALIZED && g_status != P2_MSGDIAG_FINISHED) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_INVALID_STATE;
    }
    const uint8_t *p = (const uint8_t *)(uintptr_t)param;
    uint64_t base_size = 0, size = 0;
    uint32_t mode = 0;
    memcpy(&base_size, p + 0x00, 8);
    memcpy(&size, p + 0x30, 8);
    memcpy(&mode, p + 0x38, 4);
    if (base_size != 0x30u || size != P2_MSGDIAG_PARAM_SIZE) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_ARG_NULL;
    }
    char text[P2_MSGDIAG_TEXT_MAX];
    text[0] = '\0';
    uint32_t sys_type = 0xFFFFFFFFu;
    uint64_t sub = 0;
    if (mode == P2_MSGDIAG_MODE_SYSTEM) {
        memcpy(&sub, p + 0x50, 8);
        if (!sub || !p2_hle_guest_pointer(sub, 4)) {
            pthread_mutex_unlock(&g_msgdialog_lock);
            return P2_MSGDIAG_ARG_NULL;
        }
        memcpy(&sys_type, (const void *)(uintptr_t)sub, 4);
        if (sys_type > P2_MSGDIAG_SYSTEM_TYPE_MAX) {
            pthread_mutex_unlock(&g_msgdialog_lock);
            return P2_MSGDIAG_ARG_NULL;
        }
        snprintf(text, sizeof(text), "%s", system_message_text(sys_type));
    } else if (mode == P2_MSGDIAG_MODE_USER || mode == P2_MSGDIAG_MODE_PROGRESS) {
        memcpy(&sub, p + (mode == P2_MSGDIAG_MODE_USER ? 0x40 : 0x48), 8);
        if (sub && p2_hle_guest_pointer(sub, 16)) {
            uint64_t msg = 0;
            size_t off = mode == P2_MSGDIAG_MODE_USER ? 8u : 8u;
            memcpy(&msg, (const void *)(uintptr_t)(sub + off), 8);
            read_guest_cstr(msg, text, sizeof(text));
        }
    } else {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_ARG_NULL;
    }
    g_mode = mode;
    memcpy(g_text, text, sizeof(g_text));
    g_opened_us = msgdialog_now_us();
    g_advance_us = 0;
    g_drawn_logged = 0;
    g_result_logged = 0;
    /* The press that opened the dialog is still held: record it so only a fresh
     * Cross/Circle press accepts the dialog. */
    g_pad_prev = p2_pad_current_buttons();
    g_status = P2_MSGDIAG_RUNNING;
    pthread_mutex_unlock(&g_msgdialog_lock);
    fprintf(stderr, "[hle] sceMsgDialogOpen: mode %u%s \"%s\" (shown for %u ms)\n", mode,
            mode == P2_MSGDIAG_MODE_SYSTEM ? " (system)" : "", text, msgdialog_duration_ms());
    return 0;
}

/* If the dialog is running and its display time elapsed, accept it with OK, the
 * same result a player pressing the focused OK button produces. Caller holds the
 * lock. */
static void msgdialog_poll_pad_locked(void)
{
    if (g_status != P2_MSGDIAG_RUNNING)
        return;
    const uint32_t mask = p2_pad_current_buttons();
    const uint32_t accept = P2_PAD_BTN_CROSS | P2_PAD_BTN_CIRCLE;
    if ((mask & accept) && !(g_pad_prev & accept)) {
        g_status = P2_MSGDIAG_FINISHED;
        fprintf(stderr, "[hle] sceMsgDialog: \"%s\" accepted (pad %s)\n", g_text,
                (mask & P2_PAD_BTN_CROSS) ? "Cross (OK)" : "Circle (close)");
    }
    g_pad_prev = mask;
}

static void msgdialog_poll_locked(void)
{
    if (g_status != P2_MSGDIAG_RUNNING)
        return;
    msgdialog_poll_pad_locked();
    if (g_status != P2_MSGDIAG_RUNNING)
        return;
    uint64_t elapsed_ms = (msgdialog_now_us() - g_opened_us) / 1000ull + g_advance_us / 1000ull;
    if (elapsed_ms >= msgdialog_duration_ms()) {
        g_status = P2_MSGDIAG_FINISHED;
        fprintf(stderr, "[hle] sceMsgDialog: \"%s\" accepted (OK)\n", g_text);
    }
}

static uint64_t h_msgdialog_update_status(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_msgdialog_lock);
    int before = g_status;
    msgdialog_poll_locked();
    int st = g_status;
    if (before != st && st == P2_MSGDIAG_FINISHED)
        fprintf(stderr, "[hle] sceMsgDialogUpdateStatus: FINISHED (guest poll)\n");
    pthread_mutex_unlock(&g_msgdialog_lock);
    return (uint64_t)st;
}

static uint64_t h_msgdialog_get_result(uint64_t out, uint64_t b, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_msgdialog_lock);
    if (g_status != P2_MSGDIAG_FINISHED) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_NOT_FINISHED;
    }
    uint32_t mode = g_mode;
    int log_now = !g_result_logged;
    g_result_logged = 1;
    pthread_mutex_unlock(&g_msgdialog_lock);
    if (!out || !p2_hle_guest_writable(out, 44))
        return P2_MSGDIAG_ARG_NULL;
    if (log_now)
        fprintf(stderr, "[hle] sceMsgDialogGetResult: mode %u result 0 button 1 (OK)\n", mode);
    uint8_t result[44];
    memset(result, 0, sizeof(result));
    uint32_t r0 = 0, button = 1; /* Result::OK, ButtonId::OK */
    memcpy(result + 0, &mode, 4);
    memcpy(result + 4, &r0, 4);
    memcpy(result + 8, &button, 4);
    memcpy((void *)(uintptr_t)out, result, sizeof(result));
    return 0;
}

static uint64_t h_msgdialog_terminate(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_msgdialog_lock);
    if (g_status == P2_MSGDIAG_NONE) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_NOT_INITIALIZED;
    }
    if (g_status == P2_MSGDIAG_RUNNING)
        g_status = P2_MSGDIAG_FINISHED;
    g_status = P2_MSGDIAG_NONE;
    g_text[0] = '\0';
    fprintf(stderr, "[hle] sceMsgDialogTerminate: dialog closed\n");
    pthread_mutex_unlock(&g_msgdialog_lock);
    return 0;
}

/* Not imported by this image, but part of the same CommonDialog state model. */
static uint64_t h_msgdialog_close(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_msgdialog_lock);
    if (g_status != P2_MSGDIAG_RUNNING) {
        pthread_mutex_unlock(&g_msgdialog_lock);
        return P2_MSGDIAG_NOT_RUNNING;
    }
    g_status = P2_MSGDIAG_FINISHED;
    pthread_mutex_unlock(&g_msgdialog_lock);
    return 0;
}

static uint64_t h_msgdialog_get_status(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_msgdialog_lock);
    int st = g_status;
    pthread_mutex_unlock(&g_msgdialog_lock);
    return (uint64_t)st;
}

void p2_msgdialog_reset(void)
{
    pthread_mutex_lock(&g_msgdialog_lock);
    g_status = P2_MSGDIAG_NONE;
    g_mode = 0;
    g_text[0] = '\0';
    g_opened_us = 0;
    g_advance_us = 0;
    g_drawn_logged = 0;
    g_pad_prev = 0;
    g_result_logged = 0;
    pthread_mutex_unlock(&g_msgdialog_lock);
}

void p2_msgdialog_advance_ms(unsigned ms)
{
    pthread_mutex_lock(&g_msgdialog_lock);
    g_advance_us += (uint64_t)ms * 1000ull;
    pthread_mutex_unlock(&g_msgdialog_lock);
}

int p2_msgdialog_is_running(void)
{
    pthread_mutex_lock(&g_msgdialog_lock);
    int running = g_status == P2_MSGDIAG_RUNNING;
    pthread_mutex_unlock(&g_msgdialog_lock);
    return running;
}

int p2_msgdialog_overlay_text(char *out, size_t size)
{
    if (!out || size == 0)
        return 0;
    pthread_mutex_lock(&g_msgdialog_lock);
    int running = g_status == P2_MSGDIAG_RUNNING;
    if (running)
        snprintf(out, size, "%s", g_text);
    else
        out[0] = '\0';
    pthread_mutex_unlock(&g_msgdialog_lock);
    return running;
}

/* ---- the dialog's on-screen presentation ---------------------------------- */

/* A compact 5x7 column font, upper-case only (the dialog text is folded to caps
 * here because the system overlay draws the same readable message and the port
 * carries no font rasterizer; lower-case letters map to their upper-case glyphs).
 * Each glyph is 5 column bytes, bit 0 = top row. */
static const struct {
    char ch;
    uint8_t col[5];
} k_font[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'!', {0x00, 0x00, 0x5F, 0x00, 0x00}},
    {'\'', {0x00, 0x07, 0x00, 0x00, 0x00}},
    {'(', {0x00, 0x1C, 0x22, 0x41, 0x00}},
    {')', {0x00, 0x41, 0x22, 0x1C, 0x00}},
    {'+', {0x00, 0x08, 0x1C, 0x08, 0x00}},
    {',', {0x00, 0x50, 0x30, 0x00, 0x00}},
    {'-', {0x00, 0x08, 0x08, 0x08, 0x00}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
    {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}},
    {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}},
    {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
    {'?', {0x02, 0x01, 0x51, 0x09, 0x06}},
    {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}},
    {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}},
    {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}},
    {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}},
    {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}},
    {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
    {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}},
    {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
    {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}},
    {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}},
    {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
    {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}},
    {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}},
    {'W', {0x3F, 0x40, 0x38, 0x40, 0x3F}},
    {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
    {'Y', {0x07, 0x08, 0x70, 0x08, 0x07}},
    {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
};

static const uint8_t *font_glyph(char c)
{
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
    for (size_t i = 0; i < sizeof(k_font) / sizeof(k_font[0]); i++)
        if (k_font[i].ch == c)
            return k_font[i].col;
    return k_font[0].col;
}

static void fill_rect(uint8_t *pixels, uint32_t w, uint32_t h, uint32_t pitch, int x0, int y0,
                      int rw, int rh, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    for (int y = y0; y < y0 + rh; y++) {
        if (y < 0 || (uint32_t)y >= h)
            continue;
        uint8_t *row = pixels + (size_t)y * pitch;
        for (int x = x0; x < x0 + rw; x++) {
            if (x < 0 || (uint32_t)x >= w)
                continue;
            uint8_t *px = row + (size_t)x * 4u;
            /* 8-bit alpha blend over the guest's pixels (straight alpha). */
            unsigned inv = 255u - a;
            px[0] = (uint8_t)((r * a + px[0] * inv + 127u) / 255u);
            px[1] = (uint8_t)((g * a + px[1] * inv + 127u) / 255u);
            px[2] = (uint8_t)((b * a + px[2] * inv + 127u) / 255u);
            px[3] = 255u;
        }
    }
}

static void draw_text(uint8_t *pixels, uint32_t w, uint32_t h, uint32_t pitch, int cx, int cy,
                      const char *text, int scale, uint8_t r, uint8_t g, uint8_t b)
{
    int len = (int)strlen(text);
    int glyph_adv = 6 * scale;
    int total = len > 0 ? (len * glyph_adv - scale) : 0;
    int x = cx - total / 2;
    for (int i = 0; i < len; i++, x += glyph_adv) {
        const uint8_t *col = font_glyph(text[i]);
        for (int cxi = 0; cxi < 5; cxi++)
            for (int row = 0; row < 7; row++)
                if (col[cxi] & (1u << row))
                    fill_rect(pixels, w, h, pitch, x + cxi * scale, cy + row * scale, scale, scale,
                              r, g, b, 255);
    }
}

int p2_msgdialog_draw_rgba(uint8_t *pixels, uint32_t width, uint32_t height, uint32_t pitch)
{
    if (!pixels || width < 320 || height < 180 || pitch < width * 4u)
        return 0;
    /* Poll the pad here too: the guest can stop polling scePadReadState while a
     * modal system dialog is up, but the frames keep flipping, so the dialog's
     * own poll still sees Cross (OK) / Circle (close). */
    pthread_mutex_lock(&g_msgdialog_lock);
    msgdialog_poll_pad_locked();
    pthread_mutex_unlock(&g_msgdialog_lock);
    char text[P2_MSGDIAG_TEXT_MAX];
    int running = p2_msgdialog_overlay_text(text, sizeof(text));
    if (!running)
        return 0;

    /* Dim the menu behind the modal system dialog. */
    fill_rect(pixels, width, height, pitch, 0, 0, (int)width, (int)height, 0, 0, 0, 110);

    int pw = (int)(width * 54u / 100u);
    int ph = (int)(height * 26u / 100u);
    if (pw > 820) pw = 820;
    if (ph > 300) ph = 300;
    if (pw < 300) pw = 300;
    if (ph < 150) ph = 150;
    int px = ((int)width - pw) / 2;
    int py = ((int)height - ph) / 2;

    /* Shadow, panel, border, header strip. */
    fill_rect(pixels, width, height, pitch, px + 8, py + 10, pw, ph, 0, 0, 0, 140);
    fill_rect(pixels, width, height, pitch, px, py, pw, ph, 28, 34, 48, 250);
    fill_rect(pixels, width, height, pitch, px, py, pw, 2, 74, 144, 226, 255);
    fill_rect(pixels, width, height, pitch, px, py + ph - 2, pw, 2, 74, 144, 226, 255);
    fill_rect(pixels, width, height, pitch, px, py, 2, ph, 74, 144, 226, 255);
    fill_rect(pixels, width, height, pitch, px + pw - 2, py, 2, ph, 74, 144, 226, 255);
    fill_rect(pixels, width, height, pitch, px, py, pw, 34, 40, 82, 140, 255);

    int title_scale = width >= 1280 ? 2 : 1;
    draw_text(pixels, width, height, pitch, (int)width / 2, py + 9,
              "PLAYSTATION STORE", title_scale, 235, 242, 255);

    /* Fold and wrap the message into at most three centred lines. */
    char folded[P2_MSGDIAG_TEXT_MAX];
    int out = 0;
    for (int i = 0; text[i] && out + 1 < (int)sizeof(folded); i++) {
        char c = text[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        folded[out++] = c;
    }
    folded[out] = '\0';
    int msg_scale = width >= 1280 ? 3 : 2;
    int max_chars = (pw - 80) / (6 * msg_scale);
    if (max_chars < 8) max_chars = 8;
    int lines = 0;
    int start = 0;
    int y = py + 56;
    while (folded[start] && lines < 3) {
        int take = (int)strlen(folded + start);
        if (take > max_chars) {
            take = max_chars;
            while (take > 1 && folded[start + take - 1] != ' ')
                take--;
        }
        char line[P2_MSGDIAG_TEXT_MAX];
        memcpy(line, folded + start, (size_t)take);
        line[take] = '\0';
        draw_text(pixels, width, height, pitch, (int)width / 2, y, line, msg_scale, 240, 244, 250);
        y += 10 * msg_scale + 8;
        start += take;
        while (folded[start] == ' ')
            start++;
        lines++;
    }

    /* The focused OK button. */
    int bw = 132, bh = 40;
    int bx = (int)width / 2 - bw / 2;
    int by = py + ph - bh - 22;
    fill_rect(pixels, width, height, pitch, bx, by, bw, bh, 52, 120, 214, 255);
    fill_rect(pixels, width, height, pitch, bx, by, bw, 2, 140, 196, 255, 255);
    fill_rect(pixels, width, height, pitch, bx, by + bh - 2, bw, 2, 140, 196, 255, 255);
    draw_text(pixels, width, height, pitch, (int)width / 2, by + 12, "OK",
              width >= 1280 ? 2 : 1, 255, 255, 255);

    pthread_mutex_lock(&g_msgdialog_lock);
    int first = !g_drawn_logged;
    if (first)
        g_drawn_logged = 1;
    char shown[P2_MSGDIAG_TEXT_MAX];
    snprintf(shown, sizeof(shown), "%s", text);
    pthread_mutex_unlock(&g_msgdialog_lock);
    if (first)
        fprintf(stderr, "[hle] MsgDialog overlay drawn: \"%s\" (%s)\n", shown,
                shown[0] ? "system dialog" : "empty message");
    return 1;
}

const p2_hle_export p2_hle_msgdialog[] = {
    {"libSceMsgDialog", 0x943AB1698D546C4Aull, "sceMsgDialogInitialize", h_msgdialog_initialize},
    {"libSceMsgDialog", 0x6F4E878740CF11A1ull, "sceMsgDialogOpen", h_msgdialog_open},
    {"libSceMsgDialog", 0x78FC3F92A6667A5Aull, "sceMsgDialogTerminate", h_msgdialog_terminate},
    {"libSceMsgDialog", 0xE9F202DD72ADDA4Dull, "sceMsgDialogUpdateStatus",
     h_msgdialog_update_status},
    {"libSceMsgDialog", 0x2EBF28BC71FD97A0ull, "sceMsgDialogGetResult", h_msgdialog_get_result},
    {"libSceMsgDialog", 0x2CE6B1C4E86A4E92ull, "sceMsgDialogClose", h_msgdialog_close},
    {"libSceMsgDialog", 0x8E87D3B2F8E6A1C7ull, "sceMsgDialogGetStatus", h_msgdialog_get_status},
    {NULL, 0, NULL, NULL},
};
