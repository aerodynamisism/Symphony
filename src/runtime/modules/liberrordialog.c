/* libSceErrorDialog: the four exports this image imports, with the API's state model.
 *
 * Measured 2026-12-09. The front end now reaches its save-data and trophy setup, and then
 * the engine opens an error dialog and polls it: `sceErrorDialogOpen` once, and
 * `sceErrorDialogUpdateStatus` **21,471 times in a 60 s run** (stub dump,
 * `P2_IMPORT_SUMMARY=1`). Every one of those calls answered 0 through the
 * unimplemented-import path, and 0 is the API's NONE status, not its FINISHED value, so
 * the engine's `while (status != FINISHED)` loop could never end. Nothing was drawn while
 * it waited: the loading screen had been released and the dialog that replaced it was
 * never finished.
 *
 * The model is taken from the references, not invented:
 *   - resogun-recomp `src/runtime_np.c:100-146` (a PS4 title recompiled the way this port
 *     is) supplies the lifecycle and the error values: status 0 NONE, 1 INITIALIZED,
 *     3 FINISHED; `dialog_open` on a headless run finishes at once with the note
 *     "finished at once (offline, no dialog UI)", initialize is idempotent-until-open with
 *     `ALREADY_INITIALIZED` 0x80B80004, terminate returns `NOT_INITIALIZED` 0x80B80003
 *     when it was never initialized, and a missing parameter is `ARG_NULL` 0x80B8000D.
 *   - shadPS4 `src/core/libraries/ime/error_dialog.cpp:120-205` agrees on the status
 *     values (through `CommonDialog::Status`, `system/commondialog.h:14-19`) and gives the
 *     parameter layout at `:126-131` - `{s32 size; s32 errorCode; u32 userId; s32
 *     reserved}` - and the same 0x80B800xx error set.
 *   - resogun-recomp `:139-146` also reads the error code from the parameter's second
 *     word (`param[1]`), which is the `errorCode` field above.
 *
 * This is a headless port: there is no window to click OK in, so Open completes the
 * dialog at once - the sequence a player accepting the dialog produces, which is the same
 * choice resogun-recomp records. The error code is printed once, because the engine shows
 * this dialog when something failed and the code is the only part of that failure the
 * system layer can report.
 */
#include "runtime/modules.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define P2_ERROR_DIALOG_NONE 0
#define P2_ERROR_DIALOG_INITIALIZED 1
#define P2_ERROR_DIALOG_FINISHED 3

/* CommonDialog error values, shadPS4 `system/commondialog.h` / resogun-recomp :100-103. */
#define P2_ERROR_DIALOG_NOT_INITIALIZED 0x80B80003ull
#define P2_ERROR_DIALOG_ALREADY_INITIALIZED 0x80B80004ull
#define P2_ERROR_DIALOG_ARG_NULL 0x80B8000Dull

/* OrbisErrorDialogParam: size at +0, errorCode at +4, userId at +8 (shadPS4 :126-131). */
#define P2_ERROR_DIALOG_PARAM_SIZE 0x10u
#define P2_ERROR_DIALOG_PARAM_ERROR 0x04u
#define P2_ERROR_DIALOG_PARAM_USER 0x08u

static int g_error_dialog_status = P2_ERROR_DIALOG_NONE;
static unsigned g_error_dialog_reports;

static uint64_t h_error_dialog_initialize(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                          uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    if (g_error_dialog_status != P2_ERROR_DIALOG_NONE)
        return P2_ERROR_DIALOG_ALREADY_INITIALIZED;
    g_error_dialog_status = P2_ERROR_DIALOG_INITIALIZED;
    return 0;
}

static uint64_t h_error_dialog_open(uint64_t param, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!param || !p2_hle_guest_pointer(param, P2_ERROR_DIALOG_PARAM_SIZE))
        return P2_ERROR_DIALOG_ARG_NULL;
    if (g_error_dialog_status != P2_ERROR_DIALOG_INITIALIZED &&
        g_error_dialog_status != P2_ERROR_DIALOG_FINISHED)
        return P2_ERROR_DIALOG_NOT_INITIALIZED;
    int32_t error_code = 0;
    uint32_t user_id = 0;
    memcpy(&error_code, (const void *)(uintptr_t)(param + P2_ERROR_DIALOG_PARAM_ERROR),
           sizeof(error_code));
    memcpy(&user_id, (const void *)(uintptr_t)(param + P2_ERROR_DIALOG_PARAM_USER), sizeof(user_id));
    if (g_error_dialog_reports < 8) {
        g_error_dialog_reports++;
        fprintf(stderr,
                "[hle] sceErrorDialogOpen: error 0x%08x user %u -> shown and accepted at once "
                "(no dialog UI on this port)\n",
                (unsigned)error_code, user_id);
    }
    g_error_dialog_status = P2_ERROR_DIALOG_FINISHED;
    return 0;
}

/* sceErrorDialogUpdateStatus() -> the current status. It does not advance it: the game
 * decides when the dialog is done with, exactly as the reference's UI does. */
static uint64_t h_error_dialog_update_status(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                             uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)g_error_dialog_status;
}

static uint64_t h_error_dialog_terminate(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                         uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    if (g_error_dialog_status == P2_ERROR_DIALOG_NONE)
        return P2_ERROR_DIALOG_NOT_INITIALIZED;
    g_error_dialog_status = P2_ERROR_DIALOG_NONE;
    return 0;
}

/* Declared in the unit test; never called outside it. */
void p2_errordialog_reset(void);

void p2_errordialog_reset(void)
{
    g_error_dialog_status = P2_ERROR_DIALOG_NONE;
    g_error_dialog_reports = 0;
}

const p2_hle_export p2_hle_errordialog[] = {
    {"libSceErrorDialog", 0x23CF0A0A19729D2Bull, "sceErrorDialogInitialize",
     h_error_dialog_initialize},
    {"libSceErrorDialog", 0x336645FC294B8606ull, "sceErrorDialogOpen", h_error_dialog_open},
    {"libSceErrorDialog", 0x596886BA1F577E04ull, "sceErrorDialogUpdateStatus",
     h_error_dialog_update_status},
    {"libSceErrorDialog", 0xF570312B63CCC24Full, "sceErrorDialogTerminate",
     h_error_dialog_terminate},
    {NULL, 0, NULL, NULL},
};
