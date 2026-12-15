/* libSceNpWebApi + libSceMsgDialog + libSceNpCommerce: the store transaction's
 * context/request lifecycle, the honest offline SendRequest answer, and the
 * system dialog that the guest's store path opens on its empty catalog.
 *
 * The defect this pins: all 11 NpWebApi, 5 MsgDialog and 7 NpCommerce imports
 * were unimplemented and answered 0. CreateRequest never wrote the request id,
 * SendRequest appeared to succeed with no response, and UpdateStatus stayed
 * NONE so the app's dialog pump never reached FINISHED. This test drives every
 * export through the export table at the image's NID, the way the guest does.
 */
#include "runtime/modules.h"
#include "runtime/modules/libcommondialog.h"
#include "runtime/modules/libpad.h"
#include "dialog_test_hooks.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
            return 1;                                                              \
        }                                                                          \
    } while (0)

static p2_hle_fn entry(const char *lib, const char *name, uint64_t nid)
{
    const p2_hle_export *e = p2_hle_lookup(lib, nid);
    if (!e || strcmp(e->name, name) != 0) {
        fprintf(stderr, "FAIL %s.%s is not registered at its NID\n", lib, name);
        return NULL;
    }
    return e->fn;
}

static uint8_t g_pool[0x400];
static unsigned char g_online_id[20];
static uint8_t g_msg_param[0x88];
static uint8_t g_sys_param[0x20];
static uint8_t g_dialog_result[44];
static uint8_t g_commerce_result[0x20];

int main(void)
{
    p2_hle_set_guest_range((uint64_t)(uintptr_t)g_pool,
                           (uint64_t)(uintptr_t)(g_pool + sizeof(g_pool)));

    p2_hle_fn w_init = entry("libSceNpWebApi", "sceNpWebApiInitialize", 0x1B70272CD7510631ull);
    p2_hle_fn w_term = entry("libSceNpWebApi", "sceNpWebApiTerminate", 0x6ACCF74ED22A185Full);
    p2_hle_fn w_ctx = entry("libSceNpWebApi", "sceNpWebApiCreateContext", 0xC7563BCA261293B7ull);
    p2_hle_fn w_delctx = entry("libSceNpWebApi", "sceNpWebApiDeleteContext",
                               0x5D48DDB124D36775ull);
    p2_hle_fn w_req = entry("libSceNpWebApi", "sceNpWebApiCreateRequest",
                            0xADD82CE59D4CC85Cull);
    p2_hle_fn w_delreq = entry("libSceNpWebApi", "sceNpWebApiDeleteRequest",
                               0x9E842095EBBE28B1ull);
    p2_hle_fn w_send = entry("libSceNpWebApi", "sceNpWebApiSendRequest", 0x9156CBE212F72BBCull);
    p2_hle_fn w_status = entry("libSceNpWebApi", "sceNpWebApiGetHttpStatusCode",
                               0x936D74A0A80FF346ull);
    p2_hle_fn w_read = entry("libSceNpWebApi", "sceNpWebApiReadData", 0x090B4F45217A0ECFull);
    p2_hle_fn w_hdr = entry("libSceNpWebApi", "sceNpWebApiGetHttpResponseHeaderValue",
                            0x5702792F41E2820Dull);
    p2_hle_fn w_hdrlen = entry("libSceNpWebApi", "sceNpWebApiGetHttpResponseHeaderValueLength",
                               0xEF8DD9CC4073955Full);
    p2_hle_fn m_init = entry("libSceMsgDialog", "sceMsgDialogInitialize", 0x943AB1698D546C4Aull);
    p2_hle_fn m_open = entry("libSceMsgDialog", "sceMsgDialogOpen", 0x6F4E878740CF11A1ull);
    p2_hle_fn m_term = entry("libSceMsgDialog", "sceMsgDialogTerminate", 0x78FC3F92A6667A5Aull);
    p2_hle_fn m_update = entry("libSceMsgDialog", "sceMsgDialogUpdateStatus",
                               0xE9F202DD72ADDA4Dull);
    p2_hle_fn m_get = entry("libSceMsgDialog", "sceMsgDialogGetResult", 0x2EBF28BC71FD97A0ull);
    p2_hle_fn c_init = entry("libSceNpCommerce", "sceNpCommerceDialogInitialize",
                             0xD1A4766969906A5Eull);
    p2_hle_fn c_open = entry("libSceNpCommerce", "sceNpCommerceDialogOpen",
                             0x0DF4820D10371236ull);
    p2_hle_fn c_term = entry("libSceNpCommerce", "sceNpCommerceDialogTerminate",
                             0x9BF23DD806F9D16Full);
    p2_hle_fn c_update = entry("libSceNpCommerce", "sceNpCommerceDialogUpdateStatus",
                               0x2D1E5CC0530C0951ull);
    p2_hle_fn c_get = entry("libSceNpCommerce", "sceNpCommerceDialogGetResult",
                            0xAF8D9B59C41BB596ull);
    p2_hle_fn c_show = entry("libSceNpCommerce", "sceNpCommerceShowPsStoreIcon",
                             0x0C79B0B1AE92F137ull);
    p2_hle_fn c_hide = entry("libSceNpCommerce", "sceNpCommerceHidePsStoreIcon",
                             0x76CA8256C34CD198ull);
    if (!w_init || !w_term || !w_ctx || !w_delctx || !w_req || !w_delreq || !w_send ||
        !w_status || !w_read || !w_hdr || !w_hdrlen || !m_init || !m_open || !m_term ||
        !m_update || !m_get || !c_init || !c_open || !c_term || !c_update || !c_get || !c_show ||
        !c_hide)
        return 1;

    setenv("P2_NP_SIGNIN_MS", "0", 1);
    p2_npwebapi_reset();
    p2_msgdialog_reset();
    p2_npcommerce_reset();
    p2_commondialog_reset();

    /* The guest profile exports the local account name in upper case; keep the
     * process environment's default identity so CreateContext's match passes. */
    memset(g_online_id, 0, sizeof(g_online_id));
    p2_np_online_id_current(g_online_id);

    /* ---- NpWebApi lifecycle ---- */
    CHECK(w_init(0, 0x20000, 0, 0, 0, 0) == 1); /* libCtxId is a positive id */
    uint64_t libctx = 1;
    uint32_t title_ctx = (uint32_t)w_ctx(libctx, (uint64_t)(uintptr_t)g_online_id, 0, 0, 0, 0);
    CHECK((int32_t)title_ctx > 0);
    CHECK((title_ctx >> 16) == 1);

    const char *group = "commerce";
    const char *path = "/v1/commerce/categories";
    int64_t req_id = 0;
    CHECK(w_req(title_ctx, (uint64_t)(uintptr_t)group, (uint64_t)(uintptr_t)path, 0, 0,
                (uint64_t)(uintptr_t)&req_id) == 0);
    CHECK(req_id > 0);
    CHECK(((uint64_t)req_id >> 32) == title_ctx);

    /* SendRequest is the honest offline answer: no PSN session, so NOT_SIGNED_IN. */
    uint64_t send_ret = w_send((uint64_t)req_id, 0, 0, 0, 0, 0);
    CHECK((int32_t)(uint32_t)send_ret == (int32_t)0x80552907u);

    int32_t http_status = -1;
    CHECK(w_status((uint64_t)req_id, (uint64_t)(uintptr_t)&http_status, 0, 0, 0, 0) == 0);
    CHECK(http_status == 0);

    uint8_t body[16];
    CHECK(w_read((uint64_t)req_id, (uint64_t)(uintptr_t)body, sizeof(body), 0, 0, 0) == 0);
    uint64_t hlen = 99;
    const char *field = "Content-Type";
    CHECK(w_hdrlen((uint64_t)req_id, (uint64_t)(uintptr_t)field,
                   (uint64_t)(uintptr_t)&hlen, 0, 0, 0) == 0);
    CHECK(hlen == 0);
    char hval[32];
    hval[0] = 'x';
    CHECK(w_hdr((uint64_t)req_id, (uint64_t)(uintptr_t)field,
                (uint64_t)(uintptr_t)hval, sizeof(hval), 0, 0) == 0);
    CHECK(hval[0] == '\0');

    CHECK(w_delreq((uint64_t)req_id, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)w_send((uint64_t)req_id, 0, 0, 0, 0, 0) == (int32_t)0x80552906u);
    CHECK(w_delctx(title_ctx, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)w_delctx(title_ctx, 0, 0, 0, 0, 0) == (int32_t)0x80552905u);
    /* DeleteContext removed only the user context: the library context can bind the
     * same identity again. */
    title_ctx = (uint32_t)w_ctx(libctx, (uint64_t)(uintptr_t)g_online_id, 0, 0, 0, 0);
    CHECK((int32_t)title_ctx > 0);
    CHECK(w_term(libctx, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)w_term(libctx, 0, 0, 0, 0, 0) == (int32_t)0x80552904u);
    CHECK(w_init(0, 0x20000, 0, 0, 0, 0) == 2);
    title_ctx = (uint32_t)w_ctx(2, (uint64_t)(uintptr_t)g_online_id, 0, 0, 0, 0);
    CHECK((int32_t)title_ctx > 0);

    /* ---- MsgDialog: the empty-store system message the guest opens ---- */
    p2_msgdialog_reset();
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)m_init(0, 0, 0, 0, 0, 0) ==
          (int32_t)0x80B80001u); /* common dialog not initialized yet */
    p2_commondialog_reset();
    p2_hle_fn common_init = entry("libSceCommonDialog", "sceCommonDialogInitialize",
                                  0xba85292c6364ca09ull);
    CHECK(common_init && common_init(0, 0, 0, 0, 0, 0) == 0);
    CHECK(m_init(0, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)m_init(0, 0, 0, 0, 0, 0) == (int32_t)0x80B80004u);

    memset(g_msg_param, 0, sizeof(g_msg_param));
    memset(g_sys_param, 0, sizeof(g_sys_param));
    uint64_t base_size = 0x30, param_size = 0x88, sys_ptr = (uint64_t)(uintptr_t)g_sys_param;
    uint32_t mode = 3, sys_type = 0;
    memcpy(g_msg_param + 0x00, &base_size, 8);
    memcpy(g_msg_param + 0x30, &param_size, 8);
    memcpy(g_msg_param + 0x38, &mode, 4);
    memcpy(g_msg_param + 0x50, &sys_ptr, 8);
    memcpy(g_sys_param + 0, &sys_type, 4);

    CHECK(m_open((uint64_t)(uintptr_t)g_msg_param, 0, 0, 0, 0, 0) == 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 2); /* RUNNING: the dialog is on screen */
    char text[128];
    CHECK(p2_msgdialog_overlay_text(text, sizeof(text)) == 1);
    CHECK(strcmp(text, "No product available in the store.") == 0);
    uint8_t frame[64 * 64 * 4];
    memset(frame, 0x80, sizeof(frame));
    CHECK(p2_msgdialog_draw_rgba(frame, 64, 64, 64 * 4) == 0); /* too small: refused */
    static uint8_t big[640 * 360 * 4];
    memset(big, 0x80, sizeof(big));
    CHECK(p2_msgdialog_draw_rgba(big, 640, 360, 640 * 4) == 1);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 2); /* still running before the timeout */
    CHECK((int32_t)(uint32_t)m_get((uint64_t)(uintptr_t)g_dialog_result, 0, 0, 0, 0, 0) ==
          (int32_t)0x80B80005u); /* not finished */
    p2_msgdialog_advance_ms(7000);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 3); /* FINISHED after the display window */
    CHECK(m_get((uint64_t)(uintptr_t)g_dialog_result, 0, 0, 0, 0, 0) == 0);
    uint32_t out_mode = 0, out_result = 9, out_button = 0;
    memcpy(&out_mode, g_dialog_result + 0, 4);
    memcpy(&out_result, g_dialog_result + 4, 4);
    memcpy(&out_button, g_dialog_result + 8, 4);
    CHECK(out_mode == 3 && out_result == 0 && out_button == 1);
    CHECK(p2_msgdialog_overlay_text(text, sizeof(text)) == 0); /* finished: no longer drawn */
    CHECK(m_term(0, 0, 0, 0, 0, 0) == 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 0);

    /* ---- MsgDialog: pad Cross (OK) / Circle (close) accepts the running modal ---- */
    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);
    CHECK(m_init(0, 0, 0, 0, 0, 0) == 0);
    /* A Cross already held when the dialog opens must not dismiss it at once. */
    p2_pad_test_set_gamepad(P2_PAD_BTN_CROSS, 0, 0, 0, 0, 0, 0);
    CHECK(m_open((uint64_t)(uintptr_t)g_msg_param, 0, 0, 0, 0, 0) == 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 2);
    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 2);
    p2_pad_test_set_gamepad(P2_PAD_BTN_CROSS, 0, 0, 0, 0, 0, 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 3); /* fresh Cross = OK */
    CHECK(p2_msgdialog_overlay_text(text, sizeof(text)) == 0); /* modal gone */
    CHECK(m_get((uint64_t)(uintptr_t)g_dialog_result, 0, 0, 0, 0, 0) == 0);
    CHECK(m_term(0, 0, 0, 0, 0, 0) == 0);
    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);
    CHECK(m_init(0, 0, 0, 0, 0, 0) == 0);
    CHECK(m_open((uint64_t)(uintptr_t)g_msg_param, 0, 0, 0, 0, 0) == 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 2);
    p2_pad_test_set_gamepad(P2_PAD_BTN_CIRCLE, 0, 0, 0, 0, 0, 0);
    CHECK((uint32_t)m_update(0, 0, 0, 0, 0, 0) == 3); /* fresh Circle = close */
    CHECK(m_term(0, 0, 0, 0, 0, 0) == 0);
    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);

    /* A running system dialog consumes pad buttons for the guest, and a consumed
     * press stays hidden until it is released. */
    CHECK(p2_pad_modal_filter_buttons(P2_PAD_BTN_CROSS, 1) == 0);   /* consumed by modal */
    CHECK(p2_pad_modal_filter_buttons(P2_PAD_BTN_CROSS, 0) == 0);   /* still held: hidden */
    CHECK(p2_pad_modal_filter_buttons(0, 0) == 0);                  /* release clears the latch */
    CHECK(p2_pad_modal_filter_buttons(P2_PAD_BTN_OPTIONS, 0) == P2_PAD_BTN_OPTIONS);

    /* ---- NpCommerce: dialog lifecycle and store icon show/hide ---- */
    CHECK(c_init(0, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)c_init(0, 0, 0, 0, 0, 0) == (int32_t)0x80B80004u);
    uint32_t cmode = 0;
    memset(g_pool, 0, 0x40);
    memcpy(g_pool, &cmode, 4);
    CHECK(c_open((uint64_t)(uintptr_t)g_pool, 0, 0, 0, 0, 0) == 0);
    CHECK((uint32_t)c_update(0, 0, 0, 0, 0, 0) == 2);
    p2_npcommerce_advance_ms(2000);
    CHECK((uint32_t)c_update(0, 0, 0, 0, 0, 0) == 3);
    CHECK(c_get((uint64_t)(uintptr_t)g_commerce_result, 0, 0, 0, 0, 0) == 1);
    CHECK(c_term(0, 0, 0, 0, 0, 0) == 0);
    CHECK((int32_t)(uint32_t)c_term(0, 0, 0, 0, 0, 0) == (int32_t)0x80B80003u);
    CHECK(c_show(2, 0, 0, 0, 0, 0) == 0);
    CHECK(c_hide(0, 0, 0, 0, 0, 0) == 0);

    printf("npwebapi: all checks passed\n");
    return 0;
}
