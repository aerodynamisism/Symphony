/* libSceSaveData: the three exports this image imports, with the API's state model.
 *
 * Measured 2026-12-11 (ga). After the app leaves its sign-in notice it runs its own
 * save-data check and calls three exports, once each, from its save-data wrapper
 * (`0x405f...`/`0x4060...`), with the arguments the trace printed:
 *
 *   `sceSaveDataInitialize`   (stub 341, NID 0x664661b2408f5c5c) from guest `0x600021`,
 *       `(0x7f9ad4216b60)` - one parameter pointer the API ignores.
 *   `sceSaveDataDirNameSearch` (stub 347, NID 0x7722219d7abfd123) from guest `0x601004`,
 *       `(cond 0x7f9ad4216800, result 0x7f9ad42167c0)` - both on that thread's stack.
 *   `sceSaveDataTerminate`    (stub 344, NID 0xc8a0f2f12e722c0d) from guest `0x600277`,
 *       `(0x55703b59c088)`.
 *
 * Before this file every one of them was answered by the unimplemented-import path: 0,
 * which is `OK`, with no state and - for the search - no output written at all. The
 * guest therefore read whatever its own stack held where `hitNum` and `setNum` should be.
 * A returning-zero stub is not an implementation (AGENTS.md), so the state and the
 * output record exist now.
 *
 * The behaviour is taken from the references, not invented:
 *   - shadPS4 `src/core/libraries/save_data/savedata.cpp:1225-1241`: Initialize answers
 *     `OK` and is repeatable; `:1707` Terminate returns the service to uninitialized.
 *   - shadPS4 `:807-830` DirNameSearch: `NOT_INITIALIZED` 0x809F0001 before Initialize,
 *     `PARAMETER` 0x809F0000 for a null or out-of-range argument, and - the path this
 *     title takes - when no save folder exists for the title and user, `hitNum = 0`
 *     (and `setNum = 0`, the 1.70 field) with `OK`. The struct layouts are the same
 *     file's `OrbisSaveDataDirNameSearchCond` (0x40 bytes: userId +0, titleId +8,
 *     dirName +0x10, key +0x18, order +0x1c) and `OrbisSaveDataDirNameSearchResult`
 *     (0x38 bytes: hitNum +0, dirNames +8, dirNamesNum +0x10, setNum +0x14,
 *     params +0x18, infos +0x20).
 *   - the error values are shadPS4 `savedata_error.h:8-25`; fpPS4
 *     `src/ps4_libscesavedata.pas:701/704/719` and GPCS4
 *     `SceModules/SceSaveData/sce_savedata_export.cpp:12/19/27` name the same three NIDs.
 *
 * This port keeps no save store yet (`docs/MODULES.md`, M5), so the honest answer to the
 * search is an empty list, which is what a first boot on a console that has never saved
 * answers. The mount, read and write exports the guest does not call stay unimplemented
 * with their own `unknown` rows rather than being stubbed here.
 */
#include "runtime/modules.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define P2_SAVEDATA_OK 0ull
#define P2_SAVEDATA_ERROR_PARAMETER 0x809F0000ull
#define P2_SAVEDATA_ERROR_NOT_INITIALIZED 0x809F0001ull

/* OrbisSaveDataDirNameSearchCond, 0x40 bytes. */
#define P2_SAVEDATA_COND_SIZE 0x40
#define P2_SAVEDATA_COND_USER 0x00
#define P2_SAVEDATA_COND_KEY 0x18
#define P2_SAVEDATA_COND_ORDER 0x1c

/* OrbisSaveDataDirNameSearchResult, 0x38 bytes. */
#define P2_SAVEDATA_RESULT_SIZE 0x38
#define P2_SAVEDATA_RESULT_HIT 0x00
#define P2_SAVEDATA_RESULT_DIRNUM 0x10
#define P2_SAVEDATA_RESULT_SETNUM 0x14

/* Sort orders: 0 ascending, 1 descending (shadPS4 `OrbisSaveDataSortOrder`). */
#define P2_SAVEDATA_SORT_ASCENT 0u
#define P2_SAVEDATA_SORT_DESCENT 1u

static int g_initialized;
static unsigned g_terminate_calls;

/* Declared in `tests/savedata_test_hooks.h`; never called outside the unit test. */
void p2_savedata_reset(void);

void p2_savedata_reset(void)
{
    g_initialized = 0;
    g_terminate_calls = 0;
}

int p2_savedata_initialized(void)
{
    return g_initialized;
}

static uint64_t h_savedata_initialize(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                      uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* Repeatable and idempotent: the API answers OK on every call (shadPS4:1225). */
    g_initialized = 1;
    return P2_SAVEDATA_OK;
}

static uint64_t h_savedata_terminate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                     uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    g_initialized = 0;
    g_terminate_calls++;
    return P2_SAVEDATA_OK;
}

static uint64_t h_savedata_dir_name_search(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    const uint64_t cond = a1, result = a2;

    if (!g_initialized)
        return P2_SAVEDATA_ERROR_NOT_INITIALIZED;
    if (!cond || !result || !p2_hle_guest_pointer(cond, P2_SAVEDATA_COND_SIZE) ||
        !p2_hle_guest_pointer(result, P2_SAVEDATA_RESULT_SIZE))
        return P2_SAVEDATA_ERROR_PARAMETER;

    int user = 0;
    uint32_t key = 0, order = 0, dir_names_num = 0;
    memcpy(&user, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_USER), sizeof(user));
    memcpy(&key, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_KEY), sizeof(key));
    memcpy(&order, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_ORDER), sizeof(order));
    memcpy(&dir_names_num, (const void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_DIRNUM),
           sizeof(dir_names_num));
    if (order != P2_SAVEDATA_SORT_ASCENT && order != P2_SAVEDATA_SORT_DESCENT)
        return P2_SAVEDATA_ERROR_PARAMETER;

    /* No save folder for this title and user: an empty result and OK, which is what the
     * console answers for a profile that has never saved (shadPS4:824-830). */
    const uint32_t hit = 0, set = 0;
    memcpy((void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_HIT), &hit, sizeof(hit));
    memcpy((void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_SETNUM), &set, sizeof(set));

    fprintf(stderr,
            "[hle] sceSaveDataDirNameSearch: user %d, key %u, order %u, dirNamesNum %u "
            "-> 0 hit(s)%s\n",
            user, key, order, dir_names_num,
            g_terminate_calls ? " (searched after Terminate)" : "");
    return P2_SAVEDATA_OK;
}

const p2_hle_export p2_hle_savedata[] = {
    {"libSceSaveData", 0x664661b2408f5c5cull, "sceSaveDataInitialize", h_savedata_initialize},
    {"libSceSaveData", 0x7722219d7abfd123ull, "sceSaveDataDirNameSearch",
     h_savedata_dir_name_search},
    {"libSceSaveData", 0xc8a0f2f12e722c0dull, "sceSaveDataTerminate", h_savedata_terminate},
    {NULL, 0, NULL, NULL},
};
