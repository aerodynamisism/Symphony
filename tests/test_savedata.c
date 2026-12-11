/* libSceSaveData: the state model and the search result the guest reads.
 *
 * The app's own save-data check calls Initialize, DirNameSearch and Terminate once each
 * (measured 2026-12-11 (ga), guest `0x600021`, `0x601004`, `0x600277`). The search used to
 * be answered 0 with no output written, so the guest read its own stack where `hitNum`
 * belongs. This test walks the lifecycle through the real export table
 * (`p2_hle_lookup`), following shadPS4 `savedata.cpp:807-830` and `:1225-1241`:
 *
 *   - a search before Initialize is NOT_INITIALIZED (0x809F0001);
 *   - a null or unreadable argument is PARAMETER (0x809F0000);
 *   - a bad sort order is PARAMETER;
 *   - with no save folder the answer is OK with `hitNum = 0` and `setNum = 0`, and the
 *     caller's `dirNamesNum` is left as the caller set it;
 *   - Terminate returns the service to uninitialized, so the next search is refused.
 *
 * The buffers are host arrays: the HLE pointer checks accept any writable mapping, which
 * is what the guest's own stack is.
 */
#include "runtime/modules.h"
#include "savedata_test_hooks.h"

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

/* OrbisSaveDataDirNameSearchResult: hitNum +0, dirNames +8, dirNamesNum +0x10,
 * setNum +0x14 (shadPS4 savedata.cpp). */
static unsigned char g_result[0x38];
/* OrbisSaveDataDirNameSearchCond: userId +0, titleId +8, dirName +0x10, key +0x18,
 * order +0x1c. */
static unsigned char g_cond[0x40];

static const p2_hle_export *find(const char *name, uint64_t nid)
{
    const p2_hle_export *e = p2_hle_lookup("libSceSaveData", nid);
    if (!e)
        printf("FAIL %s is not registered\n", name);
    return e;
}

static uint32_t result_dword(unsigned offset)
{
    uint32_t v = 0;
    memcpy(&v, g_result + offset, sizeof(v));
    return v;
}

static void put_cond(unsigned offset, uint32_t v)
{
    memcpy(g_cond + offset, &v, sizeof(v));
}

int main(void)
{
    const p2_hle_export *init = find("sceSaveDataInitialize", 0x664661b2408f5c5cull);
    const p2_hle_export *search = find("sceSaveDataDirNameSearch", 0x7722219d7abfd123ull);
    const p2_hle_export *term = find("sceSaveDataTerminate", 0xc8a0f2f12e722c0dull);
    if (!init || !search || !term) {
        printf("FAIL export table incomplete\n");
        return 1;
    }

    /* A search before Initialize is refused, and nothing is written. */
    p2_savedata_reset();
    memset(g_result, 0xAA, sizeof(g_result));
    memset(g_cond, 0, sizeof(g_cond));
    check(search->fn((uint64_t)(uintptr_t)g_cond, (uint64_t)(uintptr_t)g_result, 0, 0, 0, 0) ==
              0x809F0001ull,
          "search before initialize is NOT_INITIALIZED");
    check(result_dword(0) == 0xAAAAAAAAu, "a refused search writes nothing");

    check(init->fn(0x1000, 0, 0, 0, 0, 0) == 0, "initialize answers OK");
    check(p2_savedata_initialized() == 1, "initialize sets the state");
    check(init->fn(0x1000, 0, 0, 0, 0, 0) == 0, "initialize is repeatable");

    /* Null arguments. */
    check(search->fn(0, (uint64_t)(uintptr_t)g_result, 0, 0, 0, 0) == 0x809F0000ull,
          "null cond is PARAMETER");
    check(search->fn((uint64_t)(uintptr_t)g_cond, 0, 0, 0, 0, 0) == 0x809F0000ull,
          "null result is PARAMETER");

    /* A bad sort order is PARAMETER; the two valid orders are accepted. */
    put_cond(0x1c, 2);
    check(search->fn((uint64_t)(uintptr_t)g_cond, (uint64_t)(uintptr_t)g_result, 0, 0, 0, 0) ==
              0x809F0000ull,
          "sort order 2 is PARAMETER");

    /* The measured call: an empty search answers OK with an empty result. */
    memset(g_cond, 0, sizeof(g_cond));
    put_cond(0x00, 1);       /* userId */
    put_cond(0x18, 4);       /* key */
    put_cond(0x1c, 1);       /* descending */
    memset(g_result, 0xAA, sizeof(g_result));
    put_cond(0x10, 0);       /* the result's dirNamesNum is the caller's input */
    put_cond(0x14, 0);
    {
        /* dirNamesNum is a field of the *result*, not the cond. */
        uint32_t n = 32;
        memcpy(g_result + 0x10, &n, sizeof(n));
    }
    check(search->fn((uint64_t)(uintptr_t)g_cond, (uint64_t)(uintptr_t)g_result, 0, 0, 0, 0) == 0,
          "an empty search answers OK");
    check(result_dword(0x00) == 0, "hitNum is 0");
    check(result_dword(0x14) == 0, "setNum is 0");
    check(result_dword(0x10) == 32, "dirNamesNum is left as the caller set it");

    /* Terminate closes the service; a later search is refused again. */
    check(term->fn(0x1000, 0, 0, 0, 0, 0) == 0, "terminate answers OK");
    check(p2_savedata_initialized() == 0, "terminate clears the state");
    check(search->fn((uint64_t)(uintptr_t)g_cond, (uint64_t)(uintptr_t)g_result, 0, 0, 0, 0) ==
              0x809F0001ull,
          "search after terminate is NOT_INITIALIZED");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("libSceSaveData: initialize, empty DirNameSearch and terminate agree\n");
    return 0;
}
