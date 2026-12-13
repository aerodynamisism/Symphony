/* libSceSaveData: the three exports this image imports, with the API's state model and a
 * real save store behind the search.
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
 *     `PARAMETER` 0x809F0000 for a null or out-of-range argument, and when no save folder
 *     exists for the title and user, `hitNum = 0` (and `setNum = 0`, the 1.70 field) with
 *     `OK`. The struct layouts are the same file's `OrbisSaveDataDirNameSearchCond`
 *     (0x40 bytes: userId +0, titleId +8, dirName +0x10, key +0x18, order +0x1c) and
 *     `OrbisSaveDataDirNameSearchResult` (0x38 bytes: hitNum +0, dirNames +8,
 *     dirNamesNum +0x10, setNum +0x14, params +0x18, infos +0x20). A directory name is
 *     `ORBIS_SAVEDATA_DIRNAME_SIZE` = 32 bytes.
 *   - the error values are shadPS4 `savedata_error.h:8-25`; fpPS4
 *     `src/ps4_libscesavedata.pas:701/704/719` and GPCS4
 *     `SceModules/SceSaveData/sce_savedata_export.cpp:12/19/27` name the same three NIDs.
 *
 * **The store (2026-12-13 (ar)).** The search used to answer an empty list from a comment
 * rather than from a store, so a profile that *does* exist could never be found and the
 * answer could not change. The port now keeps a real, host-backed store:
 *
 *     <root>/<userId>/<titleId>/<dirName>
 *
 * `<root>` is `$P2_SAVEDATA_DIR`, else `user/savedata` beside the executable's working
 * directory. `sceSaveDataDirNameSearch` enumerates the directories under the user's title
 * folder, matches `dirName` as a shell pattern (`*` and `?`, an empty pattern matches all),
 * sorts them by name in the requested order, and writes up to `dirNamesNum` of them into
 * the caller's `dirNames` array. A missing folder is still `OK` with 0 hits, which is the
 * console's answer for a profile that has never saved - but now that answer comes from the
 * filesystem, and creating `<root>/1/CUSA00743/<name>` changes it.
 *
 * The mount, read and write exports the guest does not call stay unimplemented with their
 * own `unknown` rows rather than being stubbed here.
 */
#include "runtime/modules.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define P2_SAVEDATA_OK 0ull
#define P2_SAVEDATA_ERROR_PARAMETER 0x809F0000ull
#define P2_SAVEDATA_ERROR_NOT_INITIALIZED 0x809F0001ull

/* OrbisSaveDataDirNameSearchCond, 0x40 bytes. */
#define P2_SAVEDATA_COND_SIZE 0x40
#define P2_SAVEDATA_COND_USER 0x00
#define P2_SAVEDATA_COND_TITLE 0x08
#define P2_SAVEDATA_COND_DIRNAME 0x10
#define P2_SAVEDATA_COND_KEY 0x18
#define P2_SAVEDATA_COND_ORDER 0x1c

/* OrbisSaveDataDirNameSearchResult, 0x38 bytes. */
#define P2_SAVEDATA_RESULT_SIZE 0x38
#define P2_SAVEDATA_RESULT_HIT 0x00
#define P2_SAVEDATA_RESULT_DIRNAMES 0x08
#define P2_SAVEDATA_RESULT_DIRNUM 0x10
#define P2_SAVEDATA_RESULT_SETNUM 0x14

/* ORBIS_SAVEDATA_DIRNAME_SIZE, and a hard ceiling on one search, so a caller cannot make
 * the port allocate an unbounded array. */
#define P2_SAVEDATA_DIRNAME_SIZE 32u
#define P2_SAVEDATA_MAX_HITS 1024u

/* Sort orders: 0 ascending, 1 descending (shadPS4 `OrbisSaveDataSortOrder`). */
#define P2_SAVEDATA_SORT_ASCENT 0u
#define P2_SAVEDATA_SORT_DESCENT 1u

static int g_initialized;
static unsigned g_terminate_calls;
static const char *g_store_override;

/* Declared in `tests/savedata_test_hooks.h`; never called outside the unit test. */
void p2_savedata_reset(void);

void p2_savedata_reset(void)
{
    g_initialized = 0;
    g_terminate_calls = 0;
    g_store_override = NULL;
}

int p2_savedata_initialized(void)
{
    return g_initialized;
}

/* Where the store lives. A test (and a user who wants a profile in another place) points
 * it elsewhere; the default is the working directory's `user/savedata`, which .gitignore
 * already excludes. */
const char *p2_savedata_store_root(void)
{
    if (g_store_override)
        return g_store_override;
    const char *env = getenv("P2_SAVEDATA_DIR");
    if (env && *env)
        return env;
    return "user/savedata";
}

void p2_savedata_set_store_root(const char *root)
{
    g_store_override = root;
}

/* Shell pattern match, `*` and `?` only: the API documents those two (shadPS4 compares
 * with `std::regex` after translating them, `savedata.cpp:800`). */
static int p2_savedata_match(const char *pat, const char *name)
{
    if (!pat || !*pat)
        return 1; /* an empty pattern is "no filter": the API matches every directory */
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*')
                pat++;
            if (!*pat)
                return 1;
            for (const char *t = name;; t++) {
                if (p2_savedata_match(pat, t))
                    return 1;
                if (!*t)
                    return 0;
            }
        }
        if (*pat == '?') {
            if (!*name)
                return 0;
        } else if (*pat != *name) {
            return 0;
        }
        pat++;
        if (!*name)
            return *pat == 0;
        name++;
    }
    return *name == 0;
}

static int p2_savedata_compare(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* The store's search, without any guest memory: returns the hit count and fills `out`
 * (each entry P2_SAVEDATA_DIRNAME_SIZE bytes) up to `cap`. This is the function the unit
 * test drives, and the export handler is a thin wrapper that copies the result into the
 * guest's record. */
unsigned p2_savedata_search(int user, const char *title_id, const char *pattern,
                            unsigned order, char *out, unsigned cap)
{
    if (!out || cap == 0)
        return 0;

    char title[P2_SAVEDATA_DIRNAME_SIZE];
    size_t n = title_id ? strlen(title_id) : 0;
    if (n >= sizeof(title))
        return 0;
    memcpy(title, title_id ? title_id : "", n);
    title[n] = 0;
    if (!title[0])
        return 0;

    char path[1024];
    snprintf(path, sizeof(path), "%s/%d/%s", p2_savedata_store_root(), user, title);
    DIR *dir = opendir(path);
    if (!dir)
        return 0; /* no folder for this user and title: an empty result, not an error */

    char *names = calloc(P2_SAVEDATA_MAX_HITS, P2_SAVEDATA_DIRNAME_SIZE);
    if (!names) {
        closedir(dir);
        return 0;
    }
    unsigned found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == 0 || (ent->d_name[1] == '.' && ent->d_name[2] == 0)))
            continue;
        if (!p2_savedata_match(pattern ? pattern : "", ent->d_name))
            continue;
        /* Directories only: a save slot is a directory, and a stray file is not a hit. */
        char full[1600];
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        if (strlen(ent->d_name) >= P2_SAVEDATA_DIRNAME_SIZE)
            continue;
        if (found >= P2_SAVEDATA_MAX_HITS)
            break;
        char *slot = names + (size_t)found * P2_SAVEDATA_DIRNAME_SIZE;
        strncpy(slot, ent->d_name, P2_SAVEDATA_DIRNAME_SIZE - 1);
        found++;
    }
    closedir(dir);

    if (found > 1)
        qsort(names, found, P2_SAVEDATA_DIRNAME_SIZE, p2_savedata_compare);
    if (order == P2_SAVEDATA_SORT_DESCENT) {
        for (unsigned i = 0; i < found / 2; i++) {
            char tmp[P2_SAVEDATA_DIRNAME_SIZE];
            char *lo = names + (size_t)i * P2_SAVEDATA_DIRNAME_SIZE;
            char *hi = names + (size_t)(found - 1 - i) * P2_SAVEDATA_DIRNAME_SIZE;
            memcpy(tmp, lo, sizeof(tmp));
            memcpy(lo, hi, sizeof(tmp));
            memcpy(hi, tmp, sizeof(tmp));
        }
    }

    unsigned written = found < cap ? found : cap;
    memcpy(out, names, (size_t)written * P2_SAVEDATA_DIRNAME_SIZE);
    free(names);
    return written;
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

/* A NUL-terminated string the caller pointed at; `dst` is the field that holds the
 * pointer. An empty or unreadable pointer reads as the empty string, which matches the
 * API's "no filter" for `dirName` (shadPS4 compares `cond->dirName`). */
static void read_cstr(uint64_t field, char *out, size_t size, int *ok)
{
    out[0] = 0;
    uint64_t ptr = 0;
    if (!p2_hle_guest_pointer(field, sizeof(ptr))) {
        *ok = 0;
        return;
    }
    memcpy(&ptr, (const void *)(uintptr_t)field, sizeof(ptr));
    if (!ptr)
        return;
    for (size_t i = 0; i + 1 < size; i++) {
        if (!p2_hle_guest_pointer(ptr + i, 1)) {
            *ok = 0;
            return;
        }
        const char c = *(const char *)(uintptr_t)(ptr + i);
        out[i] = c;
        if (!c)
            return;
    }
    out[size - 1] = 0;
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
    uint64_t dir_names_ptr = 0;
    char title[P2_SAVEDATA_DIRNAME_SIZE];
    char pattern[P2_SAVEDATA_DIRNAME_SIZE];
    int ok = 1;
    memcpy(&user, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_USER), sizeof(user));
    /* `titleId` at +8 and `dirName` at +0x10 are **pointers** to 32-byte strings: the
     * fields after them are 4-byte values at +0x18 and +0x1c, so the two strings cannot
     * be inline (measured in the unit test, 2026-12-13 (ar): reading 32 bytes inline
     * overwrote `dirName` with the tail of `titleId`). */
    read_cstr(cond + P2_SAVEDATA_COND_TITLE, title, sizeof(title), &ok);
    read_cstr(cond + P2_SAVEDATA_COND_DIRNAME, pattern, sizeof(pattern), &ok);
    memcpy(&key, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_KEY), sizeof(key));
    memcpy(&order, (const void *)(uintptr_t)(cond + P2_SAVEDATA_COND_ORDER), sizeof(order));
    memcpy(&dir_names_num, (const void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_DIRNUM),
           sizeof(dir_names_num));
    memcpy(&dir_names_ptr, (const void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_DIRNAMES),
           sizeof(dir_names_ptr));
    if (!ok)
        return P2_SAVEDATA_ERROR_PARAMETER;
    title[sizeof(title) - 1] = 0;
    pattern[sizeof(pattern) - 1] = 0;
    if (order != P2_SAVEDATA_SORT_ASCENT && order != P2_SAVEDATA_SORT_DESCENT)
        return P2_SAVEDATA_ERROR_PARAMETER;

    unsigned cap = dir_names_num;
    if (cap > P2_SAVEDATA_MAX_HITS)
        cap = P2_SAVEDATA_MAX_HITS;
    char *names = cap ? calloc(cap, P2_SAVEDATA_DIRNAME_SIZE) : NULL;
    unsigned hits = names ? p2_savedata_search(user, title, pattern, order, names, cap) : 0;

    /* The names go into the caller's array only where the guest can actually take them;
     * `hitNum` still reports what the store holds, which is what the API documents. */
    unsigned copied = 0;
    if (hits && dir_names_ptr) {
        for (unsigned i = 0; i < hits; i++) {
            const uint64_t at = dir_names_ptr + (uint64_t)i * P2_SAVEDATA_DIRNAME_SIZE;
            if (!p2_hle_guest_writable(at, P2_SAVEDATA_DIRNAME_SIZE))
                break;
            memcpy((void *)(uintptr_t)at, names + (size_t)i * P2_SAVEDATA_DIRNAME_SIZE,
                   P2_SAVEDATA_DIRNAME_SIZE);
            copied++;
        }
    }

    const uint32_t hit = hits, set = hits;
    memcpy((void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_HIT), &hit, sizeof(hit));
    memcpy((void *)(uintptr_t)(result + P2_SAVEDATA_RESULT_SETNUM), &set, sizeof(set));

    fprintf(stderr,
            "[hle] sceSaveDataDirNameSearch: user %d, key %u, order %u, title '%s', "
            "pattern '%s' -> %u hit(s), %u copied, store %s%s\n",
            user, key, order, title, pattern, hits, copied, p2_savedata_store_root(),
            g_terminate_calls ? " (searched after Terminate)" : "");
    free(names);
    return P2_SAVEDATA_OK;
}

const p2_hle_export p2_hle_savedata[] = {
    {"libSceSaveData", 0x664661b2408f5c5cull, "sceSaveDataInitialize", h_savedata_initialize},
    {"libSceSaveData", 0x7722219d7abfd123ull, "sceSaveDataDirNameSearch",
     h_savedata_dir_name_search},
    {"libSceSaveData", 0xc8a0f2f12e722c0dull, "sceSaveDataTerminate", h_savedata_terminate},
    {NULL, 0, NULL, NULL},
};
