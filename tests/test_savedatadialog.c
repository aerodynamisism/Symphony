/* libSceSaveDataDialog + libSceCommonDialog: the status model the guest polls.
 *
 * The frame tail at 0x4039ec60 decides whether a parked title delegate may run from
 * `sceSaveDataDialogUpdateStatus() == 3`, so the transition order is a contract, not
 * a detail. This test walks the lifecycle through the real export table
 * (`p2_hle_lookup`), following the two references the module documents:
 *
 *   - common dialog: initialize once, ALREADY_SYSTEM_INITIALIZED (0x80B80002) after
 *     that (resogun-recomp `src/runtime_services.c:277`);
 *   - save dialog: NOT_SYSTEM_INITIALIZED before that, ALREADY_INITIALIZED on a
 *     repeat, NOT_INITIALIZED when opened before initialize, ARG_NULL on a null
 *     parameter, a normal open finishing at once with button OK, a progress bar
 *     (mode 5) staying RUNNING until closed, NOT_FINISHED from GetResult until the
 *     dialog finishes, and NOT_RUNNING from Close once it has
 *     (resogun-recomp `src/runtime_services.c:288-315`);
 *   - the parameter's mode is read at +52 and its user data at +112, and the result
 *     is mode(+0), result(+4), buttonId(+8), userData(+32) (resogun-recomp:471-479 and
 *     its `save_result` at :550-563, shadPS4 savedatadialog_ui.h:186).
 *   - a progress bar closed by the game reports ButtonId::INVALID (0), as shadPS4's
 *     close finishes it (savedatadialog.cpp:29).
 *
 * The buffers are host arrays: the HLE pointer checks accept any writable mapping,
 * which is exactly what the guest's own heap is.
 */
#include "runtime/modules.h"
#include "dialog_test_hooks.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static uint64_t call(const char *library, uint64_t nid, uint64_t a1)
{
    const p2_hle_export *e = p2_hle_lookup(library, nid);
    if (!e) {
        printf("FAIL %s 0x%llx is not registered\n", library, (unsigned long long)nid);
        failures++;
        return 0xdeadbeefull;
    }
    return e->fn(a1, 0, 0, 0, 0, 0);
}

#define SAVE_INIT 0xb3d7b7f98a519f3cull
#define SAVE_OPEN 0xe2d3e1b0fe85a432ull
#define SAVE_UPDATE 0x28adc1760d5158adull
#define SAVE_RESULT 0xc84889feaaabe828ull
#define SAVE_CLOSE 0x7c7e3a2da83cf176ull
#define SAVE_TERMINATE 0x62e1f6140edacea4ull
#define COMMON_INIT 0xba85292c6364ca09ull

#define STATUS_NONE 0ull
#define STATUS_RUNNING 2ull
#define STATUS_FINISHED 3ull

#define ERR_NOT_SYSTEM_INITIALIZED 0x80B80001ull
#define ERR_ALREADY_SYSTEM_INITIALIZED 0x80B80002ull
#define ERR_NOT_INITIALIZED 0x80B80003ull
#define ERR_ALREADY_INITIALIZED 0x80B80004ull
#define ERR_NOT_FINISHED 0x80B80005ull
#define ERR_INVALID_STATE 0x80B80006ull
#define ERR_NOT_RUNNING 0x80B8000Bull
#define ERR_ARG_NULL 0x80B8000Dull

static void result_fields(const unsigned char *result, unsigned *mode, unsigned *res,
                          unsigned *button)
{
    memcpy(mode, result + 0, 4);
    memcpy(res, result + 4, 4);
    memcpy(button, result + 8, 4);
}

int main(void)
{
    unsigned char param[0x80];
    unsigned char result[0x48];

    p2_commondialog_reset();
    p2_savedatadialog_reset();
    memset(param, 0, sizeof(param));
    memset(result, 0xAA, sizeof(result));

    /* Common dialog: once per process. */
    check(call("libSceSaveDataDialog", SAVE_INIT, 0) == ERR_NOT_SYSTEM_INITIALIZED,
          "save dialog needs the common dialog first");
    check(call("libSceCommonDialog", COMMON_INIT, 0) == 0, "common dialog initialize");
    check(call("libSceCommonDialog", COMMON_INIT, 0) == ERR_ALREADY_SYSTEM_INITIALIZED,
          "common dialog initialize twice");

    /* Save dialog lifecycle. */
    check(call("libSceSaveDataDialog", SAVE_INIT, 0) == 0, "save dialog initialize");
    check(call("libSceSaveDataDialog", SAVE_INIT, 0) == ERR_ALREADY_INITIALIZED,
          "second initialize is refused");
    check(call("libSceSaveDataDialog", SAVE_OPEN, 0) == ERR_ARG_NULL,
          "open with a null parameter is refused");
    check(call("libSceSaveDataDialog", SAVE_RESULT, (uint64_t)(uintptr_t)result) ==
              ERR_NOT_FINISHED,
          "result refused before finished");
    check(call("libSceSaveDataDialog", SAVE_CLOSE, 0) == ERR_NOT_RUNNING,
          "close without a running dialog");

    /* A normal dialog completes on open: mode 2 (USER_MSG) at +52. */
    param[52] = 2;
    {
        const uint64_t user = 0x1122334455667788ull;
        memcpy(param + 112, &user, sizeof(user));
    }
    check(call("libSceSaveDataDialog", SAVE_OPEN, (uint64_t)(uintptr_t)param) == 0,
          "open with a mode");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_FINISHED,
          "an opened dialog reports FINISHED at once");
    check(call("libSceSaveDataDialog", SAVE_RESULT, (uint64_t)(uintptr_t)result) == 0,
          "result after finished");
    {
        unsigned mode = 0, res = 0xffffffffu, button = 0xffffffffu;
        result_fields(result, &mode, &res, &button);
        check(mode == 2, "result mode is the opened mode");
        check(res == 0, "result is OK");
        check(button == 1, "button is OK");
        {
            uint64_t user = 0;
            memcpy(&user, result + 32, sizeof(user));
            check(user == 0x1122334455667788ull, "result carries the parameter's user data");
        }
    }
    check(call("libSceSaveDataDialog", SAVE_CLOSE, 0) == ERR_NOT_RUNNING,
          "close after the dialog finished");

    /* A progress bar (mode 5) runs until the game closes it. */
    param[52] = 5;
    check(call("libSceSaveDataDialog", SAVE_OPEN, (uint64_t)(uintptr_t)param) == 0,
          "open a progress bar");
    check(call("libSceSaveDataDialog", SAVE_RESULT, (uint64_t)(uintptr_t)result) ==
              ERR_NOT_FINISHED,
          "a running progress bar has no result");
    check(call("libSceSaveDataDialog", SAVE_OPEN, (uint64_t)(uintptr_t)param) ==
              ERR_INVALID_STATE,
          "a second open while running is invalid state");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_RUNNING,
          "polling a progress bar reports RUNNING without finishing it");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_RUNNING,
          "a progress bar stays RUNNING until the game closes it");
    check(call("libSceSaveDataDialog", SAVE_CLOSE, 0) == 0, "close the progress bar");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_FINISHED,
          "a closed progress bar reads FINISHED");
    check(call("libSceSaveDataDialog", SAVE_RESULT, (uint64_t)(uintptr_t)result) == 0,
          "result after the progress bar finished");
    {
        unsigned mode = 0, res = 0xffffffffu, button = 0xffffffffu;
        result_fields(result, &mode, &res, &button);
        check(mode == 5, "progress result mode is 5");
        check(button == 0, "a closed progress bar reports no accepted button");
    }

    /* Terminate returns the service to uninitialized, so initialize works again. */
    check(call("libSceSaveDataDialog", SAVE_TERMINATE, 0) == 0, "terminate");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_NONE,
          "terminated dialog reads NONE");
    check(call("libSceSaveDataDialog", SAVE_OPEN, (uint64_t)(uintptr_t)param) == ERR_NOT_INITIALIZED,
          "open after terminate needs initialize");
    check(call("libSceSaveDataDialog", SAVE_INIT, 0) == 0, "initialize after terminate");
    /* Terminating a running progress bar cancels it and uninitializes the service. */
    param[52] = 5;
    check(call("libSceSaveDataDialog", SAVE_OPEN, (uint64_t)(uintptr_t)param) == 0,
          "open a progress bar to cancel");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_RUNNING, "it is running");
    check(call("libSceSaveDataDialog", SAVE_TERMINATE, 0) == 0,
          "terminate while running cancels it");
    check(call("libSceSaveDataDialog", SAVE_UPDATE, 0) == STATUS_NONE,
          "a cancelled progress bar reads NONE");
    check(call("libSceSaveDataDialog", SAVE_TERMINATE, 0) == ERR_NOT_INITIALIZED,
          "terminate while uninitialized");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("savedatadialog: status model, error paths and result layout OK\n");
    return 0;
}
