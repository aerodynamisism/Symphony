/* libSceSaveDataDialog: the six exports this game imports, with the API's state model.
 *
 * The guest imports Initialize/Open/UpdateStatus/GetResult/Close/Terminate (stubs
 * 234/235/211/212/343/213). Before this module all six were answered 0 by the
 * unimplemented-import path, so `sceSaveDataDialogUpdateStatus` never returned the
 * FINISHED value (3) the async pump at 0x4039ec60 tests for, and the title delegate
 * parked in `driver+0x140` could not be drained even if the guest armed that bit.
 *
 * The model is taken from the references, not invented:
 *   - resogun-recomp `src/runtime_services.c:265-315` (a PS4 title recompiled the way
 *     this port is) supplies the lifecycle: `Open` on a normal dialog completes it at
 *     once with button OK, while a progress bar (mode 5) stays RUNNING until the game
 *     closes it; `Close` requires RUNNING; `GetResult` refuses with NOT_FINISHED
 *     (0x80B80005) otherwise and writes result OK; `Terminate` returns the service to
 *     uninitialized. `UpdateStatus` therefore reports the status without changing it:
 *     a progress dialog must not finish before the game that is showing it does.
 *   - resogun-recomp `src/runtime_services.c:471-479` gives the parameter offsets it
 *     reads from the title it recompiled: mode at +52, type at +56, user data at
 *     +112. Its `save_result` (`:550-563`) copies the dialog's user data to result+32,
 *     through the plain field rather than the caller's pointers.
 *   - ChonkyStation4 `OS/Libraries/SceSaveDataDialog/SceSaveDataDialog.cpp` and shadPS4
 *     `src/core/libraries/save_data/dialog/savedatadialog.cpp` agree on the status
 *     values 0 NONE / 1 INITIALIZED / 2 RUNNING / 3 FINISHED and on the 0x80B800xx
 *     error set (`system/commondialog.h`). shadPS4's close finishes the dialog with
 *     `ButtonId::INVALID` (`savedatadialog.cpp:29`, `savedatadialog_ui.h:41`), so a
 *     closed progress bar reports no button, not OK.
 *   - The result layout is shadPS4's `OrbisSaveDataDialogResult`
 *     (`savedatadialog_ui.h:186`, `savedatadialog_ui.cpp:50-60`): mode(+0), result(+4),
 *     buttonId(+8), dirName(+16), param(+24), userData(+32).
 *
 * This is a headless port: there is no on-screen dialog to click, so a normal dialog
 * finishes on Open. That is a behaviour choice the references also make, not a
 * placeholder: the guest sees the sequence a player accepting the default button
 * produces, and GetResult reports result OK with the mode the dialog was opened with.
 */
#include "runtime/modules.h"
#include "runtime/modules/libcommondialog.h"

#include <string.h>

#define P2_DIALOG_STATUS_NONE 0
#define P2_DIALOG_STATUS_INITIALIZED 1
#define P2_DIALOG_STATUS_RUNNING 2
#define P2_DIALOG_STATUS_FINISHED 3

/* SaveDataDialogMode::PROGRESS_BAR (shadPS4 savedatadialog_ui.h). */
#define P2_SAVE_DIALOG_MODE_PROGRESS_BAR 5u

/* CommonDialog::Error, shadPS4 system/commondialog.h. */
#define P2_DIALOG_OK 0ull
#define P2_DIALOG_ERROR_NOT_SYSTEM_INITIALIZED 0x80B80001ull
#define P2_DIALOG_ERROR_NOT_INITIALIZED 0x80B80003ull
#define P2_DIALOG_ERROR_ALREADY_INITIALIZED 0x80B80004ull
#define P2_DIALOG_ERROR_NOT_FINISHED 0x80B80005ull
#define P2_DIALOG_ERROR_INVALID_STATE 0x80B80006ull
#define P2_DIALOG_ERROR_NOT_RUNNING 0x80B8000Bull
#define P2_DIALOG_ERROR_ARG_NULL 0x80B8000Dull

/* CommonDialog::Result and ButtonId (shadPS4 savedatadialog_ui.h:41). */
#define P2_DIALOG_RESULT_OK 0u
#define P2_DIALOG_BUTTON_INVALID 0u
#define P2_DIALOG_BUTTON_OK 1u

/* OrbisSaveDataDialogParam: mode at +52, user data at +112 (resogun-recomp:471-479).
 * Reading through +0x70 proves the caller passed a full parameter before any field is
 * written; the mode is the only one that changes the state machine, and the user data is
 * copied back out by GetResult. */
#define P2_SAVE_DIALOG_PARAM_MODE 0x34u
#define P2_SAVE_DIALOG_PARAM_USER_DATA 0x70u
#define P2_SAVE_DIALOG_PARAM_READ 0x78u
/* OrbisSaveDataDialogResult: mode, result, buttonId, dirName*, param*, userData. */
#define P2_SAVE_DIALOG_RESULT_USER_DATA 0x20u
#define P2_SAVE_DIALOG_RESULT_SIZE 0x48u

static int g_initialized;
static int g_status = P2_DIALOG_STATUS_NONE;
static unsigned g_mode;
static unsigned g_button;
static uint64_t g_user_data;

static uint64_t h_save_dialog_initialize(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                         uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!p2_commondialog_initialized())
        return P2_DIALOG_ERROR_NOT_SYSTEM_INITIALIZED;
    if (g_initialized)
        return P2_DIALOG_ERROR_ALREADY_INITIALIZED;
    g_initialized = 1;
    g_status = P2_DIALOG_STATUS_INITIALIZED;
    return P2_DIALOG_OK;
}

/* sceSaveDataDialogOpen(const OrbisSaveDataDialogParam *param) */
static uint64_t h_save_dialog_open(uint64_t param, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!param || !p2_hle_guest_pointer(param, P2_SAVE_DIALOG_PARAM_READ))
        return P2_DIALOG_ERROR_ARG_NULL;
    if (!g_initialized)
        return P2_DIALOG_ERROR_NOT_INITIALIZED;
    if (g_status == P2_DIALOG_STATUS_RUNNING)
        return P2_DIALOG_ERROR_INVALID_STATE;
    memcpy(&g_mode, (const void *)(uintptr_t)(param + P2_SAVE_DIALOG_PARAM_MODE), sizeof(g_mode));
    memcpy(&g_user_data, (const void *)(uintptr_t)(param + P2_SAVE_DIALOG_PARAM_USER_DATA),
           sizeof(g_user_data));
    if (g_mode == P2_SAVE_DIALOG_MODE_PROGRESS_BAR) {
        /* A progress bar reports the game's own work: it runs until Close. */
        g_status = P2_DIALOG_STATUS_RUNNING;
        g_button = P2_DIALOG_BUTTON_INVALID;
    } else {
        /* Any other dialog completes at once, as resogun-recomp:288-292 does. */
        g_status = P2_DIALOG_STATUS_FINISHED;
        g_button = P2_DIALOG_BUTTON_OK;
    }
    return P2_DIALOG_OK;
}

/* sceSaveDataDialogUpdateStatus(): reports the status without advancing it. A progress
 * dialog is finished by the game's own Close, not by the poll that asks about it. */
static uint64_t h_save_dialog_update_status(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                            uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (unsigned)g_status;
}

/* sceSaveDataDialogGetResult(OrbisSaveDataDialogResult *result) */
static uint64_t h_save_dialog_get_result(uint64_t result, uint64_t b, uint64_t c, uint64_t d,
                                         uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (g_status != P2_DIALOG_STATUS_FINISHED)
        return P2_DIALOG_ERROR_NOT_FINISHED;
    if (!result || !p2_hle_guest_pointer(result, P2_SAVE_DIALOG_RESULT_SIZE))
        return P2_DIALOG_ERROR_ARG_NULL;
    /* mode(+0), result(+4), buttonId(+8) and userData(+32). dirName(+16) and param(+24)
     * are pointers the *caller* stored in the result and the references write through
     * them; this port has no dialog data to copy, and writing those words would clobber
     * the guest's own addresses, so they are left untouched. */
    {
        unsigned fields[3];
        fields[0] = g_mode;
        fields[1] = P2_DIALOG_RESULT_OK;
        fields[2] = g_button;
        memcpy((void *)(uintptr_t)result, fields, sizeof(fields));
        memcpy((void *)(uintptr_t)(result + P2_SAVE_DIALOG_RESULT_USER_DATA), &g_user_data,
               sizeof(g_user_data));
    }
    return P2_DIALOG_OK;
}

static uint64_t h_save_dialog_close(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                    uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (g_status != P2_DIALOG_STATUS_RUNNING)
        return P2_DIALOG_ERROR_NOT_RUNNING;
    g_status = P2_DIALOG_STATUS_FINISHED;
    /* A closed progress bar has no accepted button (shadPS4 finishes with INVALID). */
    g_button = P2_DIALOG_BUTTON_INVALID;
    return P2_DIALOG_OK;
}

static uint64_t h_save_dialog_terminate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                        uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* Terminating a running dialog cancels it; either way the service returns to
     * uninitialized so the next Initialize is accepted (resogun-recomp:312-315). */
    if (!g_initialized)
        return P2_DIALOG_ERROR_NOT_INITIALIZED;
    g_initialized = 0;
    g_status = P2_DIALOG_STATUS_NONE;
    g_mode = 0;
    g_button = P2_DIALOG_BUTTON_INVALID;
    g_user_data = 0;
    return P2_DIALOG_OK;
}

const p2_hle_export p2_hle_savedatadialog[] = {
    {"libSceSaveDataDialog", 0xb3d7b7f98a519f3cull, "sceSaveDataDialogInitialize",
     h_save_dialog_initialize},
    {"libSceSaveDataDialog", 0xe2d3e1b0fe85a432ull, "sceSaveDataDialogOpen", h_save_dialog_open},
    {"libSceSaveDataDialog", 0x28adc1760d5158adull, "sceSaveDataDialogUpdateStatus",
     h_save_dialog_update_status},
    {"libSceSaveDataDialog", 0xc84889feaaabe828ull, "sceSaveDataDialogGetResult",
     h_save_dialog_get_result},
    {"libSceSaveDataDialog", 0x7c7e3a2da83cf176ull, "sceSaveDataDialogClose", h_save_dialog_close},
    {"libSceSaveDataDialog", 0x62e1f6140edacea4ull, "sceSaveDataDialogTerminate",
     h_save_dialog_terminate},
    {NULL, 0, NULL, NULL},
};

/* Declared in `tests/dialog_test_hooks.h`; never called outside the unit test. */
void p2_savedatadialog_reset(void);

void p2_savedatadialog_reset(void)
{
    g_initialized = 0;
    g_status = P2_DIALOG_STATUS_NONE;
    g_mode = 0;
    g_button = P2_DIALOG_BUTTON_INVALID;
    g_user_data = 0;
}
