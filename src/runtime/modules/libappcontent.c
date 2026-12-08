/* libSceAppContent: the application's own content inventory, including the add-on
 * content (DLC) this dump ships beside the game folder.
 *
 * Measured (docs/BOOTLOG.md, 2026-12-09 (ks)): the app driver calls
 * `sceAppContentInitialize` (NID 0x47D940F363AB68DB from guest 0x39b840) during
 * start-up, asks `sceAppContentAppParamGetInt` (NID 0xF7D6FCD88297A47E from guest
 * 0x1765c9), and enumerates its add-on content with
 * `sceAppContentGetAddcontInfoList` (NID 0xC6777C049CC0C669, two calls from guest
 * 0x5f6c27). All three were unimplemented, so initialize answered 0 without writing
 * the boot record, the param query answered 0 without writing the value, and the
 * enumeration answered 0 without writing a list - the engine reads its own uninitialised
 * stack as \"how many add-ons are installed\".
 *
 * The inventory is the user's own DLC folder, read at run time and never copied into
 * the repository (AGENTS.md, \"bring your own dump\"): `<parent of the game folder>/DLC/
 * <title id>/<entitlement label>/sce_sys/param.sfo`. The title id is the dump's own
 * `TITLE_ID`, read from `<game>/sce_sys/param.sfo`; the folder name is only a fallback,
 * because a user may keep the dump in a folder named after the game (\"Peggle 2\") rather
 * than after its title id. On a PS4 that directory name is the
 * unified entitlement label the list reports, which is why the reference searches its
 * add-on paths for a folder whose `CONTENT_ID` tail matches the requested label
 * (shadPS4 app_content.cpp `sceAppContentAddcontMount`). A folder without
 * `sce_sys/param.sfo` is not installed content and is skipped.
 *
 * The list semantics and the two structures are the reference's (app_content.h/.cpp,
 * GPL-2.0, read for behaviour; docs/REFERENCES.md):
 *
 *   OrbisAppContentBootParam { char reserved1[4]; u32 attr; char reserved2[32] }
 *   OrbisAppContentAddcontInfo {
 *       OrbisNpUnifiedEntitlementLabel entitlement_label; // char data[17]; char pad[3]
 *       OrbisAppContentAddcontDownloadStatus status;      // u32
 *   }
 *
 * `list_num == 0` (or a null list) is the API's count query: `*hit_num` receives the
 * number of matching entries and nothing is written to a list. Every entry this
 * runtime can find is reported as Installed (4): the folder exists on disk, which is
 * what \"installed\" means here; there is no download queue to be in.
 *
 * Service labels: the reference reads each add-on's service label from its own
 * metadata. This dump's folder layout does not carry one, so the inventory is filed
 * under label 0 - the base application's label, and the one the guest asks for - and a
 * query for any other label honestly reports zero matches rather than relabelling the
 * content. The gate `P2_APPCONTENT=1` prints what was found and what the guest asked.
 */
#include "runtime/modules.h"
#include "runtime/runtime.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define P2_AC_ERROR_NOT_INITIALIZED 0x80D90001ull
#define P2_AC_ERROR_PARAMETER 0x80D90002ull

/* ORBIS_APP_CONTENT_APPPARAM_ID_SKU_FLAG = 0, _SKU_FLAG_FULL = 3 (app_content.h). */
#define P2_AC_APPPARAM_ID_SKU_FLAG 0
#define P2_AC_APPPARAM_SKU_FLAG_FULL 3

#define P2_AC_LABEL_SIZE 17 /* ORBIS_NP_UNIFIED_ENTITLEMENT_LABEL_SIZE */
#define P2_AC_INFO_SIZE 24  /* label(20) + status(u32) */
#define P2_AC_STATUS_OFFSET 20
#define P2_AC_STATUS_INSTALLED 4u /* OrbisAppContentAddcontDownloadStatus::Installed */
#define P2_AC_MAX_ADDCONT 64
#define P2_AC_SERVICE_LABEL 0u

typedef struct {
    char label[P2_AC_LABEL_SIZE];
} p2_addcont_entry;

static p2_addcont_entry g_addcont[P2_AC_MAX_ADDCONT];
static unsigned g_addcont_count;
static int g_addcont_scanned;
static int g_initialized;
static unsigned g_reports;

/* Declared here because the SFO reader below reports through the same gate. */
static int gate_on(void);

/* ---- the application's own param.sfo ------------------------------------- */
/* `sceAppContentAppParamGetInt` ids 1..4 are USER_DEFINED_PARAM_1..4, and the
 * measurement says the guest asks for **id 1** (`[hle] sceAppContentAppParamGetInt(1)`
 * from guest 0x1765c9), which the dump's own `sce_sys/param.sfo` defines as 743. So the
 * value is read from that file at run time, never copied into the repository.
 *
 * The format is Sony's PSF (SFO v1.01): a 20-byte header - magic 0x46535000, version,
 * and the absolute file offsets of the key table, the data table and the entry count -
 * then 16-byte entries of `{ u16 key_offset, u16 format, u32 length, u32 max_length,
 * u32 data_offset }` whose offsets are absolute too. Format 0x0404 is a little-endian
 * int32, which is the only one this reader needs: every USER_DEFINED_PARAM_a is such a
 * value (the dump's are 743, 0, 0, 0). A key the file does not carry is the API's
 * parameter error, which is what the reference answers when its PSF lookup finds
 * nothing (shadPS4 app_content.cpp). */
#define P2_SFO_MAGIC 0x46535000u
#define P2_SFO_FORMAT_STRING 0x0204u
#define P2_SFO_FORMAT_INT32 0x0404u
#define P2_SFO_MAX_BYTES 8192u

static unsigned char g_sfo[P2_SFO_MAX_BYTES];
static size_t g_sfo_size;
static int g_sfo_loaded;

static void sfo_load(void)
{
    if (g_sfo_loaded)
        return;
    g_sfo_loaded = 1;
    const char *game = p2_runtime_game_dir();
    if (!game || !*game)
        return;
    char path[P2_PATH_MAX * 2];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", game);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (gate_on())
            fprintf(stderr, "[gate] app content: no param.sfo at %s\n", path);
        return;
    }
    g_sfo_size = fread(g_sfo, 1, sizeof(g_sfo), f);
    fclose(f);
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* Looks `key` up and stores its int32 value. 1 when found. */
static int sfo_get_int(const char *key, int *out)
{
    sfo_load();
    if (g_sfo_size < 20 || rd32(g_sfo) != P2_SFO_MAGIC)
        return 0;
    uint32_t key_table = rd32(g_sfo + 8);
    uint32_t data_table = rd32(g_sfo + 12);
    uint32_t count = rd32(g_sfo + 16);
    for (uint32_t i = 0; i < count; i++) {
        size_t entry = 20 + (size_t)i * 16;
        if (entry + 16 > g_sfo_size)
            return 0;
        uint16_t key_off = rd16(g_sfo + entry);
        uint16_t format = rd16(g_sfo + entry + 2);
        uint32_t length = rd32(g_sfo + entry + 4);
        uint32_t data_off = rd32(g_sfo + entry + 12);
        if ((size_t)key_table + key_off >= g_sfo_size)
            continue;
        const char *name = (const char *)(g_sfo + key_table + key_off);
        size_t room = g_sfo_size - (size_t)key_table - key_off;
        if (strlen(name) < room && strcmp(name, key) == 0) {
            if (format != P2_SFO_FORMAT_INT32 || length < 4 ||
                (size_t)data_table + data_off + 4 > g_sfo_size)
                return 0;
            *out = (int)rd32(g_sfo + data_table + data_off);
            return 1;
        }
    }
    return 0;
}

static int gate_on(void)
{
    const char *g = getenv("P2_APPCONTENT");
    return g && *g && *g != '0';
}

/* Looks `key` up and stores its UTF-8 string value (SFO format 0x0204). 1 when found
 * and the value fits in `out`. */
static int sfo_get_str(const char *key, char *out, size_t cap)
{
    sfo_load();
    if (cap == 0 || g_sfo_size < 20 || rd32(g_sfo) != P2_SFO_MAGIC)
        return 0;
    uint32_t key_table = rd32(g_sfo + 8);
    uint32_t data_table = rd32(g_sfo + 12);
    uint32_t count = rd32(g_sfo + 16);
    for (uint32_t i = 0; i < count; i++) {
        size_t entry = 20 + (size_t)i * 16;
        if (entry + 16 > g_sfo_size)
            return 0;
        uint16_t key_off = rd16(g_sfo + entry);
        uint16_t format = rd16(g_sfo + entry + 2);
        uint32_t length = rd32(g_sfo + entry + 4);
        uint32_t data_off = rd32(g_sfo + entry + 12);
        if ((size_t)key_table + key_off >= g_sfo_size)
            continue;
        const char *name = (const char *)(g_sfo + key_table + key_off);
        size_t room = g_sfo_size - (size_t)key_table - key_off;
        if (strlen(name) < room && strcmp(name, key) == 0) {
            if (format != P2_SFO_FORMAT_STRING || length == 0 ||
                (size_t)data_table + data_off + length > g_sfo_size)
                return 0;
            const char *value = (const char *)(g_sfo + data_table + data_off);
            size_t n = 0;
            while (n < length && value[n])
                n++;
            if (n >= cap)
                n = cap - 1;
            memcpy(out, value, n);
            out[n] = '\0';
            return 1;
        }
    }
    return 0;
}

/* The title id the add-on tree is filed under. The dump's own `TITLE_ID` is the
 * authority; the folder name is used only when the file or the key is absent. */
static int title_id(char *out, size_t cap)
{
    if (sfo_get_str("TITLE_ID", out, cap))
        return 1;
    const char *game = p2_runtime_game_dir();
    if (!game || !*game || cap == 0)
        return 0;
    char dir[P2_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", game);
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = 0;
    const char *slash = strrchr(dir, '/');
    snprintf(out, cap, "%s", slash ? slash + 1 : dir);
    return out[0] != '\0';
}

/* The DLC root for the loaded game folder: a sibling of the game folder named DLC,
 * then the title id. Nothing is assumed about where the user keeps the dump. */
static int addcont_root(char *out, size_t cap)
{
    const char *game = p2_runtime_game_dir();
    if (!game || !*game)
        return 0;
    char id[P2_AC_LABEL_SIZE];
    if (!title_id(id, sizeof(id)))
        return 0;
    char dir[P2_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", game);
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = 0;
    char *slash = strrchr(dir, '/');
    if (slash)
        snprintf(out, cap, "%.*s/DLC/%s", (int)(slash - dir), dir, id);
    else
        snprintf(out, cap, "DLC/%s", id);
    return 1;
}

/* Enumerate once per process: the inventory cannot change under a running title. */
static void addcont_scan(void)
{
    if (g_addcont_scanned)
        return;
    g_addcont_scanned = 1;
    char root[P2_PATH_MAX];
    if (!addcont_root(root, sizeof(root))) {
        fprintf(stderr, "[hle] app content: no game folder, so no add-on content\n");
        return;
    }
    DIR *d = opendir(root);
    if (!d) {
        if (gate_on())
            fprintf(stderr, "[gate] app content: no add-on folder at %s\n", root);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && g_addcont_count < P2_AC_MAX_ADDCONT) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char sfo[P2_PATH_MAX * 2];
        snprintf(sfo, sizeof(sfo), "%s/%s/sce_sys/param.sfo", root, e->d_name);
        struct stat st;
        if (stat(sfo, &st) != 0 || !S_ISREG(st.st_mode))
            continue; /* not an installed add-on */
        size_t len = strlen(e->d_name);
        if (len >= P2_AC_LABEL_SIZE)
            len = P2_AC_LABEL_SIZE - 1;
        memcpy(g_addcont[g_addcont_count].label, e->d_name, len);
        g_addcont[g_addcont_count].label[len] = '\0';
        g_addcont_count++;
    }
    closedir(d);
    fprintf(stderr, "[hle] app content: %u add-on(s) installed under %s\n", g_addcont_count, root);
}

/* sceAppContentInitialize(const OrbisAppContentInitParam *, OrbisAppContentBootParam *),
 * NID 0x47D940F363AB68DB. The boot record's meaningful field is `attr` at +4; it is
 * written zero because this runtime has neither a patch nor an add-on installed state
 * to report as an attribute of the boot (the reference leaves it 0 as well). Only that
 * one field is written: the caller's record is its own local, and over-long HLE writes
 * are what tripped the guest's stack canary once already (docs/BOOTLOG.md (dl)). */
static uint64_t h_app_content_initialize(uint64_t init_param, uint64_t boot_param, uint64_t c,
                                         uint64_t d, uint64_t e, uint64_t f)
{
    (void)init_param; (void)c; (void)d; (void)e; (void)f;
    if (boot_param && p2_hle_guest_writable(boot_param + 4, 4))
        *(uint32_t *)(uintptr_t)(boot_param + 4) = 0; /* OrbisAppContentBootParam.attr */
    g_initialized = 1;
    if (gate_on() && g_reports < 8) {
        g_reports++;
        fprintf(stderr, "[gate] sceAppContentInitialize(boot=0x%llx): attr 0\n",
                (unsigned long long)boot_param);
    }
    return 0;
}

/* sceAppContentAppParamGetInt(OrbisAppContentAppParamId paramId, int *value), NID
 * 0xF7D6FCD88297A47E. Id 0 is APPPARAM_ID_SKU_FLAG and this dump is the full title
 * (`CATEGORY gd`, one full CONTENT_ID in param.sfo; docs/GAME_FILES.md), so the answer
 * is SKU_FLAG_FULL (3). Ids 1..4 are USER_DEFINED_PARAM_1..4 from the application's
 * own param.sfo, read at run time (`sfo_get_int`); the guest asks for id 1, which that
 * file defines as 743. An id with no key in the file is the API's parameter error. */
static uint64_t h_app_param_get_int(uint64_t param_id, uint64_t value, uint64_t c, uint64_t d,
                                    uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!value || !p2_hle_guest_writable(value, sizeof(int)))
        return P2_AC_ERROR_PARAMETER;
    if ((uint32_t)param_id == P2_AC_APPPARAM_ID_SKU_FLAG) {
        *(int *)(uintptr_t)value = P2_AC_APPPARAM_SKU_FLAG_FULL;
        if (gate_on())
            fprintf(stderr, "[gate] sceAppContentAppParamGetInt(0) -> SKU_FLAG_FULL (3)\n");
        return 0;
    }
    if ((uint32_t)param_id >= 1 && (uint32_t)param_id <= 4) {
        char key[32];
        snprintf(key, sizeof(key), "USER_DEFINED_PARAM_%u", (unsigned)(uint32_t)param_id);
        int found = 0;
        if (sfo_get_int(key, &found)) {
            *(int *)(uintptr_t)value = found;
            if (gate_on())
                fprintf(stderr, "[gate] sceAppContentAppParamGetInt(%u) -> %s = %d\n",
                        (unsigned)(uint32_t)param_id, key, found);
            return 0;
        }
    }
    fprintf(stderr, "[hle] sceAppContentAppParamGetInt(%llu): the application's param.sfo has no "
                    "value for this id\n",
            (unsigned long long)param_id);
    return P2_AC_ERROR_PARAMETER;
}

/* sceAppContentGetAddcontInfoList(u32 service_label, OrbisAppContentAddcontInfo *list,
 * u32 list_num, u32 *hit_num), NID 0xC6777C049CC0C669. The guest calls it twice: once
 * as the count query (`list_num == 0`) and once with a buffer. Both are served from
 * the scanned inventory. */
static uint64_t h_get_addcont_info_list(uint64_t service_label, uint64_t list, uint64_t list_num,
                                        uint64_t hit_num, uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    if (!g_initialized)
        return P2_AC_ERROR_NOT_INITIALIZED;
    if ((uint32_t)service_label > 7)
        return P2_AC_ERROR_PARAMETER;
    addcont_scan();
    unsigned matching = (uint32_t)service_label == P2_AC_SERVICE_LABEL ? g_addcont_count : 0;

    if (list_num == 0 || !list) {
        if (!hit_num || !p2_hle_guest_writable(hit_num, sizeof(uint32_t)))
            return P2_AC_ERROR_PARAMETER;
        *(uint32_t *)(uintptr_t)hit_num = matching;
        if (gate_on())
            fprintf(stderr, "[gate] addcont list count query(label %u) -> %u\n",
                    (unsigned)service_label, matching);
        return 0;
    }
    if (!hit_num || !p2_hle_guest_writable(hit_num, sizeof(uint32_t)))
        return P2_AC_ERROR_PARAMETER;
    if (!p2_hle_guest_writable(list, (uint64_t)(uint32_t)list_num * P2_AC_INFO_SIZE))
        return P2_AC_ERROR_PARAMETER;

    unsigned want = matching < (uint32_t)list_num ? matching : (uint32_t)list_num;
    unsigned char *out = (unsigned char *)(uintptr_t)list;
    for (unsigned i = 0; i < want; i++) {
        unsigned char *entry = out + (size_t)i * P2_AC_INFO_SIZE;
        memset(entry, 0, P2_AC_INFO_SIZE);
        memcpy(entry, g_addcont[i].label, strlen(g_addcont[i].label));
        *(uint32_t *)(entry + P2_AC_STATUS_OFFSET) = P2_AC_STATUS_INSTALLED;
    }
    *(uint32_t *)(uintptr_t)hit_num = want;
    if (gate_on())
        fprintf(stderr, "[gate] addcont list(label %u, %u slot(s)) -> %u entr(y/ies)\n",
                (unsigned)service_label, (unsigned)(uint32_t)list_num, want);
    return 0;
}

const p2_hle_export p2_hle_appcontent[] = {
    {"libSceAppContent", 0x47D940F363AB68DBull, "sceAppContentInitialize",
     h_app_content_initialize},
    {"libSceAppContent", 0xF7D6FCD88297A47Eull, "sceAppContentAppParamGetInt",
     h_app_param_get_int},
    {"libSceAppContent", 0xC6777C049CC0C669ull, "sceAppContentGetAddcontInfoList",
     h_get_addcont_info_list},

    {NULL, 0, NULL, NULL},
};
