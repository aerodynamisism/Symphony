/* libSceNpManager's callback pump and libSceAppContent's add-on inventory.
 *
 * Two contracts the guest depends on, exercised through the real export tables:
 *
 *   - NP: `sceNpRegisterStateCallback` stores one callback and a duplicate is
 *     CALLBACK_ALREADY_REGISTERED (0x80550008); `sceNpCheckCallback` is the API's
 *     single delivery point, so the registered callback runs exactly once with the
 *     signed-out state (1) and a null NpId, and not again on later polls; without a
 *     PSN session `sceNpGetNpId`/`sceNpGetOnlineId` answer SIGNED_OUT (0x80550006)
 *     and leave the caller's buffer untouched (shadPS4 np_manager.cpp / np_error.h).
 *   - App content: a boot record's attr is written zero once initialized; the SKU
 *     flag is FULL (3); `sceAppContentGetAddcontInfoList` answers the count query and
 *     fills a list of `OrbisAppContentAddcontInfo` (label[17]+pad[3], u32 status at
 *     +20) from the DLC folder beside the game folder, reporting each installed
 *     add-on as status 4 — and files nothing under a service label it was not found in.
 *
 * The DLC tree is a temporary one this test builds and removes; the real dump is never
 * read (AGENTS.md: game data stays out of the repository and out of tests).
 */
#include "runtime/modules.h"
#include "runtime/runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

#define NP_REGISTER_STATE 0x55F45298F9A3F10Full
#define NP_REGISTER_PLUS 0x1889880A787E6E80ull
#define NP_CHECK 0xDD997C05E3D387D6ull
#define NP_SET_TITLE_ID 0x11CEB7CB9F65F6DCull
#define NP_GET_NP_ID 0xA7FA3BE029E83736ull
#define NP_GET_ONLINE_ID 0x5C39DC5D02095129ull

#define AC_INITIALIZE 0x47D940F363AB68DBull
#define AC_PARAM_GET_INT 0xF7D6FCD88297A47Eull
#define AC_ADDCONT_LIST 0xC6777C049CC0C669ull

#define NP_ERR_INVALID_ARGUMENT 0x80550003ull
#define NP_ERR_SIGNED_OUT 0x80550006ull
#define NP_ERR_ALREADY_REGISTERED 0x80550008ull
#define AC_ERR_NOT_INITIALIZED 0x80D90001ull
#define AC_ERR_PARAMETER 0x80D90002ull

static uint64_t call6(const char *lib, uint64_t nid, uint64_t a1, uint64_t a2, uint64_t a3,
                      uint64_t a4)
{
    const p2_hle_export *e = p2_hle_lookup(lib, nid);
    if (!e) {
        printf("FAIL %s 0x%llx is not registered\n", lib, (unsigned long long)nid);
        failures++;
        return 0xdeadbeefull;
    }
    return e->fn(a1, a2, a3, a4, 0, 0);
}

/* The state callback is guest code in a real run; here it is this host function, which
 * is what makes the delivery observable. */
static unsigned g_state_calls;
static uint64_t g_state_user;
static uint32_t g_state_state;
static uint64_t g_state_npid;
static uint64_t g_state_userdata;

static uint64_t state_callback(uint64_t user, uint64_t state, uint64_t np_id, uint64_t userdata)
{
    g_state_calls++;
    g_state_user = user;
    g_state_state = (uint32_t)state;
    g_state_npid = np_id;
    g_state_userdata = userdata;
    return 0;
}

static unsigned g_plus_calls;
static uint64_t plus_callback(uint64_t user, uint64_t event, uint64_t userdata)
{
    (void)user; (void)event; (void)userdata;
    g_plus_calls++;
    return 0;
}

static int make_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("cannot create %s: %s\n", path, strerror(errno));
        return 0;
    }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
    return 1;
}

int main(void)
{
    /* ---- NP ------------------------------------------------------------- */
    check(call6("libSceNpManager", NP_REGISTER_STATE, 0, 0x1234, 0, 0) ==
              NP_ERR_INVALID_ARGUMENT,
          "a null state callback is refused");
    check(call6("libSceNpManager", NP_REGISTER_STATE, (uint64_t)(uintptr_t)state_callback, 0x1122,
                0, 0) == 0,
          "register the state callback");
    check(call6("libSceNpManager", NP_REGISTER_STATE, (uint64_t)(uintptr_t)state_callback, 0x3344,
                0, 0) == NP_ERR_ALREADY_REGISTERED,
          "a second state callback is refused");
    check(call6("libSceNpManager", NP_REGISTER_PLUS, 0, 0, 0, 0) == NP_ERR_INVALID_ARGUMENT,
          "a null plus callback is refused");
    check(call6("libSceNpManager", NP_REGISTER_PLUS, (uint64_t)(uintptr_t)plus_callback, 0x5566,
                0, 0) == 0,
          "register the plus event callback");
    check(call6("libSceNpManager", NP_REGISTER_PLUS, (uint64_t)(uintptr_t)plus_callback, 0x7788,
                0, 0) == NP_ERR_ALREADY_REGISTERED,
          "a second plus callback is refused");

    check(call6("libSceNpManager", NP_CHECK, 0, 0, 0, 0) == 0, "sceNpCheckCallback succeeds");
    check(g_state_calls == 1, "the check pump delivers the state callback once");
    check(g_state_user == 1, "the delivered user id is the logged-in user");
    check(g_state_state == 1, "the delivered state is SignedOut");
    check(g_state_npid == 0, "a signed-out event carries no NpId");
    check(g_state_userdata == 0x1122, "the delivery carries the registration's userdata");
    check(call6("libSceNpManager", NP_CHECK, 0, 0, 0, 0) == 0, "a second poll succeeds");
    check(call6("libSceNpManager", NP_CHECK, 0, 0, 0, 0) == 0, "a third poll succeeds");
    check(g_state_calls == 1, "the state is delivered once, not on every poll");
    check(g_plus_calls == 0, "no plus event is invented");

    {
        unsigned char np_id[36];
        unsigned char online_id[20];
        memset(np_id, 0xAA, sizeof(np_id));
        memset(online_id, 0xAA, sizeof(online_id));
        check(call6("libSceNpManager", NP_GET_NP_ID, (uint64_t)-1,
                    (uint64_t)(uintptr_t)np_id, 0, 0) == NP_ERR_INVALID_ARGUMENT,
              "an invalid user id is refused");
        check(call6("libSceNpManager", NP_GET_NP_ID, 1, (uint64_t)(uintptr_t)np_id, 0, 0) ==
                  NP_ERR_SIGNED_OUT,
              "no PSN session reports SIGNED_OUT for the NpId");
        check(np_id[0] == 0xAA, "a refused NpId leaves the buffer untouched");
        check(call6("libSceNpManager", NP_GET_ONLINE_ID, 1, (uint64_t)(uintptr_t)online_id, 0, 0) ==
                  NP_ERR_SIGNED_OUT,
              "no PSN session reports SIGNED_OUT for the online id");
        check(online_id[0] == 0xAA, "a refused online id leaves the buffer untouched");
    }
    check(call6("libSceNpManager", NP_SET_TITLE_ID, 0, 0, 0, 0) == NP_ERR_INVALID_ARGUMENT,
          "a null title id is refused");
    {
        char title[16] = "CUSA00743";
        check(call6("libSceNpManager", NP_SET_TITLE_ID, (uint64_t)(uintptr_t)title, 9, 0, 0) == 0,
              "the title id is accepted");
    }

    /* ---- app content ---------------------------------------------------- */
    char root[256];
    snprintf(root, sizeof(root), "/tmp/p2-appcontent-%ld", (long)getpid());
    char game[300], dlcroot[310], dlc[400], lab1[420], lab2[420], dlc1[440], dlc2[440],
        plain[440], path[500];
    snprintf(game, sizeof(game), "%s/PeggleTest", root);
    snprintf(dlcroot, sizeof(dlcroot), "%s/DLC", root);
    snprintf(dlc, sizeof(dlc), "%s/PeggleTest", dlcroot);
    snprintf(lab1, sizeof(lab1), "%s/DLCLABEL00000001", dlc);
    snprintf(lab2, sizeof(lab2), "%s/DLCLABEL00000002", dlc);
    snprintf(dlc1, sizeof(dlc1), "%s/sce_sys", lab1);
    snprintf(dlc2, sizeof(dlc2), "%s/sce_sys", lab2);
    snprintf(plain, sizeof(plain), "%s/NOTANADDON", dlc);
    /* mkdir(2) is not recursive: parents before children. */
    const char *dirs[] = {root, game, dlcroot, dlc, lab1, dlc1, lab2, dlc2, plain};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        mkdir(dirs[i], 0777);
    snprintf(path, sizeof(path), "%s/param.sfo", dlc1);
    check(make_file(path, "test"), "the first add-on carries a param.sfo");
    snprintf(path, sizeof(path), "%s/param.sfo", dlc2);
    check(make_file(path, "test"), "the second add-on carries a param.sfo");

    p2_runtime rt;
    memset(&rt, 0, sizeof(rt));
    snprintf(rt.game_dir, sizeof(rt.game_dir), "%s", game);
    p2_runtime_set_global(&rt);

    {
        unsigned char boot[40];
        unsigned hit = 0xffffffffu;
        unsigned char list[8 * 24];
        memset(boot, 0xAA, sizeof(boot));
        check(call6("libSceAppContent", AC_ADDCONT_LIST, 0, (uint64_t)(uintptr_t)list, 0,
                    (uint64_t)(uintptr_t)&hit) == AC_ERR_NOT_INITIALIZED,
              "the content list needs initialize first");
        check(call6("libSceAppContent", AC_INITIALIZE, 0, (uint64_t)(uintptr_t)boot, 0, 0) == 0,
              "initialize succeeds without an init parameter");
        check(boot[4] == 0 && boot[5] == 0 && boot[6] == 0 && boot[7] == 0,
              "the boot record's attr is written zero");
        check(boot[0] == 0xAA && boot[8] == 0xAA, "no byte outside attr is written");

        {
            int value = -1;
            check(call6("libSceAppContent", AC_PARAM_GET_INT, 0, (uint64_t)(uintptr_t)&value, 0,
                        0) == 0,
                  "the SKU flag is answered");
            check(value == 3, "the SKU flag is FULL");
            check(call6("libSceAppContent", AC_PARAM_GET_INT, 9, (uint64_t)(uintptr_t)&value, 0,
                        0) == AC_ERR_PARAMETER,
                  "an unknown app param is the parameter error");
        }

        hit = 0xffffffffu;
        check(call6("libSceAppContent", AC_ADDCONT_LIST, 0, 0, 0, (uint64_t)(uintptr_t)&hit) == 0,
              "the count query succeeds");
        check(hit == 2, "the two folders with a param.sfo are the inventory");
        check(call6("libSceAppContent", AC_ADDCONT_LIST, 8, 0, 0, (uint64_t)(uintptr_t)&hit) ==
                  AC_ERR_PARAMETER,
              "a service label above 7 is the parameter error");

        memset(list, 0xAA, sizeof(list));
        hit = 0xffffffffu;
        check(call6("libSceAppContent", AC_ADDCONT_LIST, 0, (uint64_t)(uintptr_t)list, 8,
                    (uint64_t)(uintptr_t)&hit) == 0,
              "the list query succeeds");
        check(hit == 2, "two entries are written");
        {
            /* readdir order is the filesystem's, not this test's: each entry must be
             * one of the two folder names, and between them they must be both. */
            int seen1 = 0, seen2 = 0;
            for (unsigned i = 0; i < 2; i++) {
                const unsigned char *label = list + (size_t)i * 24;
                if (memcmp(label, "DLCLABEL00000001", 16) == 0)
                    seen1++;
                else if (memcmp(label, "DLCLABEL00000002", 16) == 0)
                    seen2++;
            }
            check(seen1 == 1 && seen2 == 1, "the two labels are the two folder names");
        }
        {
            unsigned status = 0;
            memcpy(&status, list + 20, sizeof(status));
            check(status == 4, "an installed add-on reports status Installed");
        }
        check(list[16] == 0, "the label is terminated by the padding byte");

        hit = 0xffffffffu;
        check(call6("libSceAppContent", AC_ADDCONT_LIST, 3, (uint64_t)(uintptr_t)list, 8,
                    (uint64_t)(uintptr_t)&hit) == 0,
              "a query for another service label succeeds");
        check(hit == 0, "content filed under label 0 is not reported under another label");
    }

    /* Clean up this test's own DLC tree. */
    snprintf(path, sizeof(path), "%s/param.sfo", dlc1);
    unlink(path);
    snprintf(path, sizeof(path), "%s/param.sfo", dlc2);
    unlink(path);
    for (int i = (int)(sizeof(dirs) / sizeof(dirs[0])) - 1; i >= 0; i--)
        rmdir(dirs[i]);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("np: callback pump, signed-out answers, add-on inventory OK\n");
    return 0;
}
