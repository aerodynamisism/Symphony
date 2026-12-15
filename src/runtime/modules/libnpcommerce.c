/* libSceNpCommerce: the commerce dialog and PS Store icon the front-end wraps.
 *
 * Measured (2026-12-15, store pass): the image imports seven exports of this
 * library. The front-end's `OrbisNpCommerce` wrapper calls
 * `sceNpCommerceShowPsStoreIcon(2)` from `0x405fad89` and
 * `sceNpCommerceHidePsStoreIcon` from `0x405fadb4`; the dialog half
 * (`DialogInitialize`, `DialogOpen`, `DialogUpdateStatus`, `DialogGetResult`,
 * `DialogTerminate`) is the same CommonDialog state machine shadPS4 implements
 * in `core/libraries/np/np_commerce/np_commerce.cpp` (GPL-2.0, read for
 * behaviour): NONE 0 / INITIALIZED 1 / RUNNING 2 / FINISHED 3; Initialize once,
 * Open from INITIALIZED or FINISHED, GetResult only from FINISHED, Terminate
 * clears the state. The store icon is a system overlay whose visibility is the
 * only state this port needs (no overlay is drawn while the store dialog is
 * closed, matching the guest's own show/hide calls).
 */
#include "runtime/modules.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define P2_COMMERCE_NONE 0
#define P2_COMMERCE_INITIALIZED 1
#define P2_COMMERCE_RUNNING 2
#define P2_COMMERCE_FINISHED 3

#define P2_COMMERCE_ALREADY_INITIALIZED 0x80B80004u
#define P2_COMMERCE_NOT_INITIALIZED 0x80B80003u
#define P2_COMMERCE_ARG_NULL 0x80B8000Du
#define P2_COMMERCE_INVALID_STATE 0x80B80006u
#define P2_COMMERCE_NOT_FINISHED 0x80B80005u
#define P2_COMMERCE_PARAM_INVALID 0x80B8000Au

typedef struct {
    uint32_t mode;
    int32_t user_id;
    uint32_t service_label;
    uint64_t user_data;
    uint32_t features;
} p2_commerce_state;

static pthread_mutex_t g_commerce_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_commerce_status = P2_COMMERCE_NONE;
static p2_commerce_state g_commerce_state;
static int32_t g_commerce_result = 1; /* USER_CANCELED until finished */
static int g_store_icon_visible;
static int32_t g_store_icon_pos;
static uint64_t g_commerce_opened_us;
static uint64_t g_commerce_advance_us;
static unsigned g_commerce_reports;

void p2_npcommerce_reset(void);

void p2_npcommerce_reset(void)
{
    pthread_mutex_lock(&g_commerce_lock);
    g_commerce_status = P2_COMMERCE_NONE;
    memset(&g_commerce_state, 0, sizeof(g_commerce_state));
    g_commerce_result = 1;
    g_store_icon_visible = 0;
    g_store_icon_pos = 0;
    g_commerce_opened_us = 0;
    g_commerce_advance_us = 0;
    g_commerce_reports = 0;
    pthread_mutex_unlock(&g_commerce_lock);
}

void p2_npcommerce_advance_ms(unsigned ms)
{
    pthread_mutex_lock(&g_commerce_lock);
    g_commerce_advance_us += (uint64_t)ms * 1000ull;
    pthread_mutex_unlock(&g_commerce_lock);
}

static uint64_t commerce_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* A commerce dialog needs an authenticated PSN store session, which this port
 * does not have. The system flow closes the dialog as canceled after a short
 * display window so the guest's update loop never sticks in RUNNING. */
static void commerce_finish_locked(int32_t result)
{
    g_commerce_status = P2_COMMERCE_FINISHED;
    g_commerce_result = result;
}

static uint64_t h_commerce_initialize(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    if (g_commerce_status != P2_COMMERCE_NONE) {
        pthread_mutex_unlock(&g_commerce_lock);
        return P2_COMMERCE_ALREADY_INITIALIZED;
    }
    g_commerce_status = P2_COMMERCE_INITIALIZED;
    pthread_mutex_unlock(&g_commerce_lock);
    return 0;
}

static uint64_t h_commerce_terminate(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                     uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    if (g_commerce_status == P2_COMMERCE_NONE) {
        pthread_mutex_unlock(&g_commerce_lock);
        return P2_COMMERCE_NOT_INITIALIZED;
    }
    g_commerce_status = P2_COMMERCE_NONE;
    memset(&g_commerce_state, 0, sizeof(g_commerce_state));
    pthread_mutex_unlock(&g_commerce_lock);
    return 0;
}

/* OrbisNpCommerceDialogParam (shadPS4 np_commerce.h): mode at +0, userId at +4,
 * serviceLabel at +8, numTargets at +0x0c? The fields this port reads are mode
 * and userData; the full parameter is not dereferenced past +0x30. */
static uint64_t h_commerce_open(uint64_t param, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!param || !p2_hle_guest_pointer(param, 8))
        return P2_COMMERCE_ARG_NULL;
    pthread_mutex_lock(&g_commerce_lock);
    if (g_commerce_status != P2_COMMERCE_INITIALIZED &&
        g_commerce_status != P2_COMMERCE_FINISHED) {
        pthread_mutex_unlock(&g_commerce_lock);
        return P2_COMMERCE_INVALID_STATE;
    }
    uint32_t mode = 0;
    memcpy(&mode, (const void *)(uintptr_t)param, 4);
    if (mode > 3) {
        g_commerce_status = P2_COMMERCE_FINISHED;
        g_commerce_result = (int32_t)P2_COMMERCE_PARAM_INVALID;
        pthread_mutex_unlock(&g_commerce_lock);
        return P2_COMMERCE_PARAM_INVALID;
    }
    memset(&g_commerce_state, 0, sizeof(g_commerce_state));
    g_commerce_state.mode = mode;
    if (p2_hle_guest_pointer(param, 0x24)) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)param;
        memcpy(&g_commerce_state.user_id, p + 4, 4);
        memcpy(&g_commerce_state.service_label, p + 8, 4);
        memcpy(&g_commerce_state.user_data, p + 0x10, 8);
        memcpy(&g_commerce_state.features, p + 0x18, 4);
    }
    g_commerce_result = 1;
    g_commerce_opened_us = commerce_now_us();
    g_commerce_status = P2_COMMERCE_RUNNING;
    pthread_mutex_unlock(&g_commerce_lock);
    if (g_commerce_reports < 4) {
        g_commerce_reports++;
        fprintf(stderr,
                "[hle] sceNpCommerceDialogOpen(mode %u, user %d): no PSN store session on "
                "this port\n",
                mode, g_commerce_state.user_id);
    }
    return 0;
}

static uint64_t h_commerce_update_status(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                         uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    if (g_commerce_status == P2_COMMERCE_RUNNING &&
        ((commerce_now_us() - g_commerce_opened_us) + g_commerce_advance_us) >= 1000000ull)
        commerce_finish_locked(1 /* USER_CANCELED */);
    int st = g_commerce_status;
    pthread_mutex_unlock(&g_commerce_lock);
    return (uint64_t)st;
}

/* OrbisNpCommerceDialogResult: result s32 at +0, authorized bool at +4, userData
 * at +8; GetResult returns the result code. */
static uint64_t h_commerce_get_result(uint64_t out, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    if (g_commerce_status != P2_COMMERCE_FINISHED) {
        pthread_mutex_unlock(&g_commerce_lock);
        return P2_COMMERCE_NOT_FINISHED;
    }
    int32_t result = g_commerce_result;
    uint64_t user_data = g_commerce_state.user_data;
    pthread_mutex_unlock(&g_commerce_lock);
    if (!out || !p2_hle_guest_writable(out, 0x10))
        return P2_COMMERCE_ARG_NULL;
    uint8_t authorized = 0;
    memcpy((void *)(uintptr_t)out, &result, 4);
    memcpy((void *)(uintptr_t)(out + 4), &authorized, 1);
    memcpy((void *)(uintptr_t)(out + 8), &user_data, 8);
    return (uint64_t)(int64_t)result;
}

static uint64_t h_commerce_show_icon(uint64_t pos, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                     uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    g_store_icon_visible = 1;
    g_store_icon_pos = (int32_t)pos;
    pthread_mutex_unlock(&g_commerce_lock);
    return 0;
}

static uint64_t h_commerce_hide_icon(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                     uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_commerce_lock);
    g_store_icon_visible = 0;
    pthread_mutex_unlock(&g_commerce_lock);
    return 0;
}

const p2_hle_export p2_hle_npcommerce[] = {
    {"libSceNpCommerce", 0xD1A4766969906A5Eull, "sceNpCommerceDialogInitialize",
     h_commerce_initialize},
    {"libSceNpCommerce", 0x0DF4820D10371236ull, "sceNpCommerceDialogOpen", h_commerce_open},
    {"libSceNpCommerce", 0x9BF23DD806F9D16Full, "sceNpCommerceDialogTerminate",
     h_commerce_terminate},
    {"libSceNpCommerce", 0x2D1E5CC0530C0951ull, "sceNpCommerceDialogUpdateStatus",
     h_commerce_update_status},
    {"libSceNpCommerce", 0xAF8D9B59C41BB596ull, "sceNpCommerceDialogGetResult",
     h_commerce_get_result},
    {"libSceNpCommerce", 0x0C79B0B1AE92F137ull, "sceNpCommerceShowPsStoreIcon",
     h_commerce_show_icon},
    {"libSceNpCommerce", 0x76CA8256C34CD198ull, "sceNpCommerceHidePsStoreIcon",
     h_commerce_hide_icon},
    {NULL, 0, NULL, NULL},
};
