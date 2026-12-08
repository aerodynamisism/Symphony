/* libSceCommonDialog: the subsystem every other dialog requires first.
 *
 * The guest imports exactly one export of this library (stub 190, NID
 * 0xba85292c6364ca09, `sceCommonDialogInitialize`, first from guest 0x39dc9c). It was
 * answered 0 by the unimplemented-import path before this file existed, which happened
 * to be the success value, but with no state behind it: the save-data dialog's own
 * initialize step requires the common dialog to be up, so the state has to exist.
 *
 * The behaviour is resogun-recomp `src/runtime_services.c:276-283` (a PS4 title
 * recompiled the same way): initialize once per process, and a second call reports
 * `ALREADY_SYSTEM_INITIALIZED` 0x80B80002. shadPS4
 * `src/core/libraries/system/commondialog.h` supplies the value.
 *
 * The other common-dialog argument describes a dialog that is currently shown
 * (`g_isUsed`, `g_isInitialized`); this port shows no system UI at all, so there is
 * nothing to describe, and this library's remaining exports are not imported by this
 * game (`P2_STUB_DUMP=1`).
 */
#include "runtime/modules.h"
#include "runtime/modules/libcommondialog.h"

#include <stdint.h>

static int g_initialized;

/* Declared in `tests/dialog_test_hooks.h`; never called outside the unit test. */
void p2_commondialog_reset(void);

#define P2_COMMON_DIALOG_ERROR_ALREADY_SYSTEM_INITIALIZED 0x80B80002ull

static uint64_t h_common_dialog_initialize(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (g_initialized)
        return P2_COMMON_DIALOG_ERROR_ALREADY_SYSTEM_INITIALIZED;
    g_initialized = 1;
    return 0;
}

int p2_commondialog_initialized(void)
{
    return g_initialized;
}

void p2_commondialog_reset(void)
{
    g_initialized = 0;
}

const p2_hle_export p2_hle_commondialog[] = {
    {"libSceCommonDialog", 0xba85292c6364ca09ull, "sceCommonDialogInitialize",
     h_common_dialog_initialize},
    {NULL, 0, NULL, NULL},
};
