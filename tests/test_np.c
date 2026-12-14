/* libSceNpManager's callback pump and libSceAppContent's add-on inventory.
 *
 * Two contracts the guest depends on, exercised through the real export tables:
 *
 *   - NP: `sceNpRegisterStateCallback` stores one callback and a duplicate is
 *     CALLBACK_ALREADY_REGISTERED (0x80550008); `sceNpCheckCallback` is the API's
 *     single delivery point, so the registered callback runs exactly once with the
 *     signed-in state (2) the front end needs, and not again on later polls; a
 *     signed-in user gets its identity from `sceNpGetNpId`/`sceNpGetOnlineId` in the
 *     reference's layouts, `sceNpCheckNpAvailability` resolves that online id back to
 *     the user (`np_manager.cpp:200`), the request table refuses an id it never
 *     handed out, and `P2_NP_STATE=1` still answers SIGNED_OUT (0x80550006) and leaves
 *     the caller's buffer untouched (shadPS4 np_manager.cpp / np_error.h).
 *   - App content: a boot record's attr is written zero once initialized; the SKU
 *     flag is FULL (3); `sceAppContentAppParamGetInt(1)` answers the app's own
 *     USER_DEFINED_PARAM_1; `sceAppContentGetAddcontInfoList` answers the count query
 *     and fills a list of `OrbisAppContentAddcontInfo` (label[17]+pad[3], u32 status at
 *     +20) from `DLC/<title id>/` beside the game folder, reporting each installed
 *     add-on as status 4 — and files nothing under a service label it was not found in.
 *     The title id comes from the app's `sce_sys/param.sfo`, so the game folder here is
 *     named `PeggleTest` while the add-ons sit under `DLC/CUSA12345`: a dump kept in a
 *     folder named after the game still finds its content.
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
#define NP_CREATE_REQUEST 0x1A92D00CD28809A7ull
#define NP_DELETE_REQUEST 0x4BB4139FBD8FAC3Cull
#define NP_CHECK_AVAILABILITY 0xDABB059A519695E4ull
#define NP_PARENTAL_CONTROL 0x8A5C0B338CCE9AEEull
#define NP_CHECK_PLUS 0xAFA33260992BCB3Full

#define AC_INITIALIZE 0x47D940F363AB68DBull
#define AC_PARAM_GET_INT 0xF7D6FCD88297A47Eull
#define AC_ADDCONT_LIST 0xC6777C049CC0C669ull

#define NP_ERR_INVALID_ARGUMENT 0x80550003ull
#define NP_ERR_SIGNED_OUT 0x80550006ull
#define NP_ERR_ALREADY_REGISTERED 0x80550008ull
#define NP_ERR_USER_NOT_FOUND 0x80550007ull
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

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

/* A minimal PSF/SFO with the two keys this runtime reads: `TITLE_ID` (string, 0x0204)
 * and `USER_DEFINED_PARAM_1` (little-endian int32, 0x0404). Header 20 bytes, two
 * 16-byte entries, key table at 52, data table 4-aligned after the keys. */
static int make_sfo(const char *path, const char *title_id, int param1)
{
    static const char k1[] = "TITLE_ID";
    static const char k2[] = "USER_DEFINED_PARAM_1";
    unsigned char b[192];
    size_t key_table = 20 + 2 * 16;
    size_t key2 = key_table + sizeof(k1);
    size_t data_table = (key2 + sizeof(k2) + 3u) & ~(size_t)3u;
    size_t len1 = strlen(title_id) + 1;
    size_t val2 = (data_table + len1 + 3u) & ~(size_t)3u;
    size_t size = val2 + 4;
    if (size > sizeof(b))
        return 0;
    memset(b, 0, sizeof(b));
    put32(b + 0, 0x46535000u);            /* PSF magic */
    put32(b + 4, 0x00000101u);            /* version 1.01 */
    put32(b + 8, (uint32_t)key_table);
    put32(b + 12, (uint32_t)data_table);
    put32(b + 16, 2);                     /* entry count */
    /* entry 0: TITLE_ID */
    b[20] = 0;
    b[21] = 0;
    b[22] = 0x04; b[23] = 0x02;           /* format 0x0204, string */
    put32(b + 24, (uint32_t)len1);
    put32(b + 28, (uint32_t)len1);
    put32(b + 32, 0);
    /* entry 1: USER_DEFINED_PARAM_1 */
    b[36] = (unsigned char)(sizeof(k1) & 0xff);
    b[37] = (unsigned char)((sizeof(k1) >> 8) & 0xff);
    b[38] = 0x04; b[39] = 0x04;           /* format 0x0404, int32 */
    put32(b + 40, 4);
    put32(b + 44, 4);
    put32(b + 48, (uint32_t)(val2 - data_table));
    memcpy(b + key_table, k1, sizeof(k1));
    memcpy(b + key2, k2, sizeof(k2));
    memcpy(b + data_table, title_id, len1);
    put32(b + val2, (uint32_t)param1);
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("cannot create %s: %s\n", path, strerror(errno));
        return 0;
    }
    fwrite(b, 1, size, f);
    fclose(f);
    return 1;
}

int main(void)
{
    /* The port answers SignedOut for `P2_NP_SIGNIN_MS` after the first poll and SignedIn after it, which
     * is the console's boot-time sign-in sequence (measured 2026-12-14 (ln), `docs/BOOTLOG.md`: the
     * guest's per-user apply stores `OrbisProfileData+0xbc = 2` only for the *change*). This test is
     * about the request and identity answers, so it runs with the delay at 0; the transition itself is
     * measured in the guest run (`work/logs/ln3.log`: state 1 at :1611, state 2 at :4457). */
    setenv("P2_NP_SIGNIN_MS", "0", 1);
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
    /* (nz) the delivery point is the title's frame thread, not the poll: see p2_np_deliver_pending. */
    p2_np_deliver_pending();
    check(g_state_calls == 1, "the check pump delivers the state callback once");
    check(g_state_user == 1, "the delivered user id is the logged-in user");
    check(g_state_state == 2, "the delivered state is SignedIn for this port's local user");
    check(g_state_npid == 0, "the identity is handed out through sceNpGetNpId, not the event");
    check(g_state_userdata == 0x1122, "the delivery carries the registration's userdata");
    check(call6("libSceNpManager", NP_CHECK, 0, 0, 0, 0) == 0, "a second poll succeeds");
    check(call6("libSceNpManager", NP_CHECK, 0, 0, 0, 0) == 0, "a third poll succeeds");
    p2_np_deliver_pending();
    check(g_state_calls == 1, "the state is delivered once, not on every poll");
    check(g_plus_calls == 0, "no plus event is invented");

    {
        /* The identity this port reports: the host account's name in the
         * OrbisNpOnlineId layout (16 bytes, terminator -1 at +16), and the same bytes
         * inside the 36-byte OrbisNpId the profile asks for. */
        unsigned char np_id[36];
        unsigned char online_id[20];
        memset(np_id, 0xAA, sizeof(np_id));
        memset(online_id, 0xAA, sizeof(online_id));
        check(call6("libSceNpManager", NP_GET_NP_ID, (uint64_t)-1,
                    (uint64_t)(uintptr_t)np_id, 0, 0) == NP_ERR_INVALID_ARGUMENT,
              "an invalid user id is refused");
        check(call6("libSceNpManager", NP_GET_NP_ID, 1, (uint64_t)(uintptr_t)np_id, 0, 0) == 0,
              "a signed-in user gets its NpId");
        check(call6("libSceNpManager", NP_GET_ONLINE_ID, 1, (uint64_t)(uintptr_t)online_id, 0, 0) ==
                  0,
              "a signed-in user gets its online id");
        check(np_id[16] == 0xff && online_id[16] == 0xff,
              "the online id is terminated by -1, the OrbisNpOnlineId terminator");
        check(online_id[0] != 0 && online_id[0] != 0xAA,
              "the online id is filled, not left as the buffer's own bytes");
        check(memcmp(np_id, online_id, 16) == 0, "the NpId begins with the same online id");
        check(np_id[17] == 0 && np_id[35] == 0, "the optional blocks of the NpId are zero");

        /* The request API the profile refresh drives: create, check, delete. */
        uint64_t req = call6("libSceNpManager", NP_CREATE_REQUEST, 0, 0, 0, 0);
        check(req > 0 && req < 0x1000, "sceNpCreateRequest returns a positive id");
        check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, req,
                    (uint64_t)(uintptr_t)online_id, 0, 0) == 0,
              "availability succeeds for the signed-in user's own online id");
        {
            unsigned char other[20];
            memcpy(other, online_id, sizeof(other));
            other[0] = (unsigned char)(online_id[0] == 'Z' ? 'Y' : 'Z');
            check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, req,
                        (uint64_t)(uintptr_t)other, 0, 0) == NP_ERR_USER_NOT_FOUND,
                  "an online id that is not this user's is USER_NOT_FOUND");
        }
        check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, req, 0, 0, 0) ==
                  NP_ERR_INVALID_ARGUMENT,
              "a null online id is refused");
        check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, 4095,
                    (uint64_t)(uintptr_t)online_id, 0, 0) == NP_ERR_INVALID_ARGUMENT,
              "a request id that was never created is refused");
        check(call6("libSceNpManager", NP_DELETE_REQUEST, req, 0, 0, 0) == 0,
              "sceNpDeleteRequest retires the id");
        check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, req,
                    (uint64_t)(uintptr_t)online_id, 0, 0) == NP_ERR_INVALID_ARGUMENT,
              "a retired request id is refused");
        {
            unsigned char pc = 0xAA, pc2 = 0xAA;
            int32_t plus = -1;
            check(call6("libSceNpManager", NP_PARENTAL_CONTROL, 1, 0,
                        (uint64_t)(uintptr_t)&pc, (uint64_t)(uintptr_t)&pc2) == 0,
                  "parental control info is answered");
            check(pc == 0 && pc2 == 0, "this host has no parental controls");
            check(call6("libSceNpManager", NP_CHECK_PLUS, 1, (uint64_t)(uintptr_t)&plus, 0, 0) == 0,
                  "a plus check is answered");
            check(plus == 0, "the user is not a plus member");
        }

        /* The lever: P2_NP_STATE=1 is the signed-out model the earlier passes were
         * built on, and it must still answer exactly as it did. */
        setenv("P2_NP_STATE", "1", 1);
        memset(np_id, 0xAA, sizeof(np_id));
        check(call6("libSceNpManager", NP_GET_NP_ID, 1, (uint64_t)(uintptr_t)np_id, 0, 0) ==
                  NP_ERR_SIGNED_OUT,
              "the lever: no PSN session reports SIGNED_OUT for the NpId");
        check(np_id[0] == 0xAA, "the lever: a refused NpId leaves the buffer untouched");
        {
            /* A fresh request: the earlier one was retired above, and an unknown id is
             * refused before the signed-out answer (the reference's order too). */
            uint64_t lreq = call6("libSceNpManager", NP_CREATE_REQUEST, 0, 0, 0, 0);
            check(call6("libSceNpManager", NP_CHECK_AVAILABILITY, lreq,
                        (uint64_t)(uintptr_t)online_id, 0, 0) == NP_ERR_SIGNED_OUT,
                  "the lever: availability is SIGNED_OUT");
            call6("libSceNpManager", NP_DELETE_REQUEST, lreq, 0, 0, 0);
        }
        unsetenv("P2_NP_STATE");
        check(call6("libSceNpManager", NP_GET_NP_ID, 1, (uint64_t)(uintptr_t)np_id, 0, 0) == 0,
              "the lever: clearing it restores the signed-in model");
    }
    check(call6("libSceNpManager", NP_SET_TITLE_ID, 0, 0, 0, 0) == NP_ERR_INVALID_ARGUMENT,
          "a null title id is refused");
    {
        /* `sceNpSetNpTitleId(const OrbisNpTitleId *, const OrbisNpTitleSecret *)`: two pointers,
         * 16 and 128 bytes (Kyty Network.cpp:1447 and :1510). The old test passed a length in the
         * second register, which is what this port used to expect and the guest never sends. */
        char title[16] = "CUSA00743";
        unsigned char secret[128] = {0};
        check(call6("libSceNpManager", NP_SET_TITLE_ID, (uint64_t)(uintptr_t)title, 9, 0, 0) ==
                  NP_ERR_INVALID_ARGUMENT,
              "a title id with no secret pointer is refused");
        check(call6("libSceNpManager", NP_SET_TITLE_ID, (uint64_t)(uintptr_t)title,
                    (uint64_t)(uintptr_t)secret, 0, 0) == 0,
              "a title id and secret are accepted");
    }

    /* ---- app content ---------------------------------------------------- */
    char root[256];
    snprintf(root, sizeof(root), "/tmp/p2-appcontent-%ld", (long)getpid());
    char game[300], gamesys[310], dlcroot[310], dlc[400], lab1[420], lab2[420], dlc1[440],
        dlc2[440], plain[440], path[500];
    snprintf(game, sizeof(game), "%s/PeggleTest", root);
    snprintf(gamesys, sizeof(gamesys), "%s/sce_sys", game);
    snprintf(dlcroot, sizeof(dlcroot), "%s/DLC", root);
    /* The folder name and the title id differ on purpose: the add-on tree is filed
     * under the id from param.sfo, not under the game folder's name. */
    snprintf(dlc, sizeof(dlc), "%s/CUSA12345", dlcroot);
    snprintf(lab1, sizeof(lab1), "%s/DLCLABEL00000001", dlc);
    snprintf(lab2, sizeof(lab2), "%s/DLCLABEL00000002", dlc);
    snprintf(dlc1, sizeof(dlc1), "%s/sce_sys", lab1);
    snprintf(dlc2, sizeof(dlc2), "%s/sce_sys", lab2);
    snprintf(plain, sizeof(plain), "%s/NOTANADDON", dlc);
    /* mkdir(2) is not recursive: parents before children. */
    const char *dirs[] = {root, game, gamesys, dlcroot, dlc, lab1, dlc1, lab2, dlc2, plain};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        mkdir(dirs[i], 0777);
    snprintf(path, sizeof(path), "%s/param.sfo", gamesys);
    check(make_sfo(path, "CUSA12345", 743), "the application's param.sfo is written");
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
            check(call6("libSceAppContent", AC_PARAM_GET_INT, 1, (uint64_t)(uintptr_t)&value, 0,
                        0) == 0,
                  "USER_DEFINED_PARAM_1 is answered");
            check(value == 743, "USER_DEFINED_PARAM_1 comes from the app's param.sfo");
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
    snprintf(path, sizeof(path), "%s/param.sfo", gamesys);
    unlink(path);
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
    printf("np: callback pump, signed-in identity, request API, add-on inventory OK\n");
    return 0;
}
