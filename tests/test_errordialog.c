/* libSceErrorDialog: the status model the engine's error-dialog loop waits on.
 *
 * The defect this pins: `sceErrorDialogUpdateStatus` answered 0 (the API's NONE status)
 * through the unimplemented-import path, and the engine polls it until FINISHED, so its
 * dialog loop could never end (21,471 calls in one 60 s run). This test drives the four
 * exports through the export table, the way the guest does, and asserts every transition
 * and error value the references define.
 */
#include "runtime/modules.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Not assert(): the build defines NDEBUG. A failing check must fail the test. */
#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
            return 1;                                                              \
        }                                                                          \
    } while (0)

#define P2_DIALOG_NONE 0u
#define P2_DIALOG_FINISHED 3u
#define P2_DIALOG_ALREADY_INITIALIZED 0x80B80004ull
#define P2_DIALOG_NOT_INITIALIZED 0x80B80003ull
#define P2_DIALOG_ARG_NULL 0x80B8000Dull

void p2_errordialog_reset(void);

static uint8_t g_param[0x10];

static p2_hle_fn entry(const char *name, uint64_t nid)
{
    const p2_hle_export *e = p2_hle_lookup("libSceErrorDialog", nid);
    if (!e || strcmp(e->name, name) != 0) {
        fprintf(stderr, "FAIL libSceErrorDialog.%s is not registered at its NID\n", name);
        return NULL;
    }
    return e->fn;
}

int main(void)
{
    p2_hle_set_guest_range((uint64_t)(uintptr_t)g_param, (uint64_t)(uintptr_t)(g_param + sizeof(g_param)));

    p2_hle_fn init = entry("sceErrorDialogInitialize", 0x23CF0A0A19729D2Bull);
    p2_hle_fn open = entry("sceErrorDialogOpen", 0x336645FC294B8606ull);
    p2_hle_fn status = entry("sceErrorDialogUpdateStatus", 0x596886BA1F577E04ull);
    p2_hle_fn term = entry("sceErrorDialogTerminate", 0xF570312B63CCC24Full);
    if (!init || !open || !status || !term)
        return 1;

    p2_errordialog_reset();
    CHECK(status(0, 0, 0, 0, 0, 0) == P2_DIALOG_NONE);
    CHECK(init(0, 0, 0, 0, 0, 0) == 0);
    CHECK(init(0, 0, 0, 0, 0, 0) == P2_DIALOG_ALREADY_INITIALIZED);
    /* A missing parameter is ARG_NULL; a parameter before Initialize is NOT_INITIALIZED. */
    CHECK(open(0, 0, 0, 0, 0, 0) == P2_DIALOG_ARG_NULL);

    /* A real parameter: size at +0, errorCode at +4, userId at +8. */
    int32_t size = 0x10, code = (int32_t)0x80550006u, user = 1, reserved = 0;
    memcpy(g_param + 0, &size, 4);
    memcpy(g_param + 4, &code, 4);
    memcpy(g_param + 8, &user, 4);
    memcpy(g_param + 12, &reserved, 4);

    /* Before Initialize, a valid parameter is refused with NOT_INITIALIZED. */
    p2_errordialog_reset();
    CHECK(open((uint64_t)(uintptr_t)g_param, 0, 0, 0, 0, 0) == P2_DIALOG_NOT_INITIALIZED);
    CHECK(init(0, 0, 0, 0, 0, 0) == 0);
    CHECK(open((uint64_t)(uintptr_t)g_param, 0, 0, 0, 0, 0) == 0);
    /* The headless port completes the dialog on Open: the status the poller waits for. */
    CHECK(status(0, 0, 0, 0, 0, 0) == P2_DIALOG_FINISHED);
    /* A second Open after FINISHED is allowed, as in the reference's state model. */
    CHECK(open((uint64_t)(uintptr_t)g_param, 0, 0, 0, 0, 0) == 0);
    CHECK(status(0, 0, 0, 0, 0, 0) == P2_DIALOG_FINISHED);

    CHECK(term(0, 0, 0, 0, 0, 0) == 0);
    CHECK(status(0, 0, 0, 0, 0, 0) == P2_DIALOG_NONE);
    CHECK(term(0, 0, 0, 0, 0, 0) == P2_DIALOG_NOT_INITIALIZED);

    printf("errordialog: all checks passed\n");
    return 0;
}
