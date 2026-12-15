/* libSceNpWebApi: the Web API context/request model the store transaction drives.
 *
 * Measured (2026-12-15, store pass): the store's OrbisHttpTransaction thread
 * (`0x405f2340`) calls the five NpWebApi imports this image carries:
 *   `sceNpWebApiCreateRequest` (0xADD82CE59D4CC85C) from `0x405f284f` /
 *   `0x405f29ef`, `sceNpWebApiSendRequest` (0x9156CBE212F72BBC) from
 *   `0x405f2b82` / `0x405f2bcb`, `sceNpWebApiGetHttpStatusCode`
 *   (0x936D74A0A80FF346) from `0x405f2be5`, and `sceNpWebApiReadData`
 *   (0x090B4F45217A0ECF) when a status is in 200..299. Every one of them was
 *   unimplemented and answered 0, so:
 *     - CreateRequest returned 0 and never wrote the request id at
 *       `transaction+0x20`;
 *     - SendRequest(0, ...) answered 0 (success) without storing a response;
 *     - GetHttpStatusCode(0, &status) answered 0 and never wrote the status,
 *       leaving the transaction's own status word at 0;
 *   The transaction therefore walked its status table with a status that was
 *   never reported and the marketplace driver never got a real failure.
 *
 * The model here is shadPS4's `np_web_api.cpp` / `np_web_api_internal.cpp`
 * (GPL-2.0, read for behaviour): `Initialize` creates a library context and
 * returns its positive id; `CreateContext` binds a signed-in user identity to
 * that library context and returns the title-user context id
 * (`(libCtxId << 16) | userIndex`); `CreateRequest` allocates a request id
 * `((s64)titleUserCtxId << 32) | counter`, stores api group / path / method /
 * content parameter, and writes it through the caller's out pointer.
 *
 * `SendRequest` is where the honest offline answer belongs. shadPS4 returns
 * `ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN` (0x80552907) when its network backend
 * is disabled (`np_web_api_internal.cpp`, `sendRequest`: `if
 * (!EmulatorSettings.IsShadNetEnabled()) return
 * ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN;`). This port has no PSN bearer token or
 * title credential, so a real request cannot be authenticated. SendRequest
 * therefore fails with that exact error, and the guest's own transaction code
 * logs "sceNpWebApiSendRequest failed", sets its error field and exits through
 * the original failure path. No catalog, success, or HTTP status is invented.
 *
 * Layouts and error codes are from shadPS4 `core/libraries/np/np_error.h`
 * (INVALID_ARGUMENT 0x80552902, INVALID_LIB_CONTEXT_ID 0x80552903,
 * LIB_CONTEXT_NOT_FOUND 0x80552904, USER_CONTEXT_NOT_FOUND 0x80552905,
 * REQUEST_NOT_FOUND 0x80552906, NOT_SIGNED_IN 0x80552907).
 */
#include "runtime/modules.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define P2_NP_WEBAPI_OK 0u
#define P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT 0x80552902u
#define P2_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID 0x80552903u
#define P2_NP_WEBAPI_ERROR_LIB_CONTEXT_NOT_FOUND 0x80552904u
#define P2_NP_WEBAPI_ERROR_USER_CONTEXT_NOT_FOUND 0x80552905u
#define P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND 0x80552906u
#define P2_NP_WEBAPI_ERROR_NOT_SIGNED_IN 0x80552907u

#define P2_NP_WEBAPI_MAX_LIBCONTEXTS 8
#define P2_NP_WEBAPI_MAX_USERCONTEXTS 8
#define P2_NP_WEBAPI_MAX_REQUESTS 16
#define P2_NP_WEBAPI_MAX_API_GROUP 64
#define P2_NP_WEBAPI_MAX_PATH 256

typedef struct {
    int used;
    int32_t id;
    int32_t lib_http_ctx;
    uint64_t pool_size;
} p2_webapi_libctx;

typedef struct {
    int used;
    int32_t title_user_ctx;
    int32_t lib_ctx;
    unsigned char online_id[20];
} p2_webapi_userctx;

typedef struct {
    int used;
    int64_t id;
    int32_t title_user_ctx;
    int32_t method;
    int sent;
    int32_t http_status;
    char api_group[P2_NP_WEBAPI_MAX_API_GROUP];
    char path[P2_NP_WEBAPI_MAX_PATH];
    uint64_t content_length;
    char content_type[64];
} p2_webapi_request;

static pthread_mutex_t g_webapi_lock = PTHREAD_MUTEX_INITIALIZER;
static p2_webapi_libctx g_libctx[P2_NP_WEBAPI_MAX_LIBCONTEXTS];
static p2_webapi_userctx g_userctx[P2_NP_WEBAPI_MAX_USERCONTEXTS];
static p2_webapi_request g_request[P2_NP_WEBAPI_MAX_REQUESTS];
static int32_t g_libctx_next;
static int32_t g_userctx_next;
static int64_t g_request_next;
static unsigned g_send_reports;

/* Test hook (tests/dialog_test_hooks.h); never called outside the unit test. */
void p2_npwebapi_reset(void);

void p2_npwebapi_reset(void)
{
    pthread_mutex_lock(&g_webapi_lock);
    memset(g_libctx, 0, sizeof(g_libctx));
    memset(g_userctx, 0, sizeof(g_userctx));
    memset(g_request, 0, sizeof(g_request));
    g_libctx_next = 0;
    g_userctx_next = 0;
    g_request_next = 0;
    g_send_reports = 0;
    pthread_mutex_unlock(&g_webapi_lock);
}

/* Reads a NUL-terminated guest string into buf, or returns 0 when the pointer is
 * not a readable guest string. At most cap-1 bytes are copied. */
static int read_guest_string(uint64_t addr, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return 0;
    buf[0] = '\0';
    if (!addr || !p2_hle_guest_pointer(addr, 1))
        return 0;
    for (size_t i = 0; i + 1 < cap; i++) {
        if (!p2_hle_guest_pointer(addr + i, 1))
            return 0;
        char c = *(const char *)(uintptr_t)(addr + i);
        buf[i] = c;
        if (c == '\0')
            return 1;
    }
    buf[cap - 1] = '\0';
    return 1;
}

static p2_webapi_libctx *find_libctx_locked(int32_t id)
{
    for (int i = 0; i < P2_NP_WEBAPI_MAX_LIBCONTEXTS; i++)
        if (g_libctx[i].used && g_libctx[i].id == id)
            return &g_libctx[i];
    return NULL;
}

static p2_webapi_userctx *find_userctx_locked(int32_t id)
{
    for (int i = 0; i < P2_NP_WEBAPI_MAX_USERCONTEXTS; i++)
        if (g_userctx[i].used && g_userctx[i].title_user_ctx == id)
            return &g_userctx[i];
    return NULL;
}

static p2_webapi_request *find_request_locked(int64_t id)
{
    for (int i = 0; i < P2_NP_WEBAPI_MAX_REQUESTS; i++)
        if (g_request[i].used && g_request[i].id == id)
            return &g_request[i];
    return NULL;
}

/* sceNpWebApiInitialize(s32 libHttpCtxId, u64 poolSize) -> libCtxId (>0). */
static uint64_t h_webapi_initialize(uint64_t lib_http_ctx, uint64_t pool_size, uint64_t c,
                                    uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_webapi_lock);
    int slot = -1;
    for (int i = 0; i < P2_NP_WEBAPI_MAX_LIBCONTEXTS; i++)
        if (!g_libctx[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID;
    }
    int32_t id = ++g_libctx_next;
    if (id <= 0 || id >= 0x8000)
        id = g_libctx_next = 1;
    while (find_libctx_locked(id))
        id++;
    g_libctx[slot].used = 1;
    g_libctx[slot].id = id;
    g_libctx[slot].lib_http_ctx = (int32_t)lib_http_ctx;
    g_libctx[slot].pool_size = pool_size;
    pthread_mutex_unlock(&g_webapi_lock);
    fprintf(stderr, "[hle] sceNpWebApiInitialize(libHttpCtx %d, pool 0x%llx) -> libCtx %d\n",
            (int32_t)lib_http_ctx, (unsigned long long)pool_size, id);
    return (uint64_t)(uint32_t)id;
}

/* sceNpWebApiTerminate(s32 libCtxId): tears down the library context and all of its
 * user contexts and requests. */
static uint64_t h_webapi_terminate(uint64_t lib_ctx, uint64_t b, uint64_t c, uint64_t d,
                                   uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int32_t id = (int32_t)(uint32_t)lib_ctx;
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_libctx *lc = find_libctx_locked(id);
    if (!lc) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    for (int i = 0; i < P2_NP_WEBAPI_MAX_REQUESTS; i++) {
        if (!g_request[i].used)
            continue;
        p2_webapi_userctx *uc = find_userctx_locked(g_request[i].title_user_ctx);
        if (uc && uc->lib_ctx == id)
            memset(&g_request[i], 0, sizeof(g_request[i]));
    }
    for (int i = 0; i < P2_NP_WEBAPI_MAX_USERCONTEXTS; i++)
        if (g_userctx[i].used && g_userctx[i].lib_ctx == id)
            memset(&g_userctx[i], 0, sizeof(g_userctx[i]));
    memset(lc, 0, sizeof(*lc));
    pthread_mutex_unlock(&g_webapi_lock);
    fprintf(stderr, "[hle] sceNpWebApiTerminate(libCtx %d)\n", id);
    return P2_NP_WEBAPI_OK;
}

/* sceNpWebApiCreateContext(s32 libCtxId, const OrbisNpOnlineId *onlineId) -> titleUserCtxId.
 * The caller's identity must be the signed-in local user (the same one
 * sceNpGetOnlineId hands out); a signed-out service has no Web API context,
 * which the reference reports as NOT_SIGNED_IN. */
static uint64_t h_webapi_create_context(uint64_t lib_ctx, uint64_t online_id, uint64_t c,
                                        uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int32_t id = (int32_t)(uint32_t)lib_ctx;
    if (id < 0 || id >= 0x8000)
        return P2_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID;
    if (!online_id || !p2_hle_guest_pointer(online_id, 20))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (!p2_np_signed_in())
        return P2_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
    unsigned char mine[20];
    p2_np_online_id_current(mine);
    if (memcmp(mine, (const void *)(uintptr_t)online_id, 20) != 0) {
        fprintf(stderr, "[hle] sceNpWebApiCreateContext: online id does not match the signed-in user\n");
        return P2_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
    }
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_libctx *lc = find_libctx_locked(id);
    if (!lc) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    int slot = -1;
    for (int i = 0; i < P2_NP_WEBAPI_MAX_USERCONTEXTS; i++)
        if (!g_userctx[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID;
    }
    int32_t user_idx = ++g_userctx_next;
    if (user_idx <= 0 || user_idx >= 0x10000)
        user_idx = g_userctx_next = 1;
    int32_t title_ctx = (id << 16) | (user_idx & 0xFFFF);
    while (find_userctx_locked(title_ctx))
        title_ctx++;
    g_userctx[slot].used = 1;
    g_userctx[slot].title_user_ctx = title_ctx;
    g_userctx[slot].lib_ctx = id;
    memcpy(g_userctx[slot].online_id, (const void *)(uintptr_t)online_id, 20);
    pthread_mutex_unlock(&g_webapi_lock);
    fprintf(stderr, "[hle] sceNpWebApiCreateContext(libCtx %d) -> titleUserCtx 0x%x\n", id,
            (unsigned)title_ctx);
    return (uint64_t)(uint32_t)title_ctx;
}

/* sceNpWebApiDeleteContext(s32 titleUserCtxId). */
static uint64_t h_webapi_delete_context(uint64_t title_user_ctx, uint64_t b, uint64_t c,
                                        uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int32_t id = (int32_t)(uint32_t)title_user_ctx;
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_userctx *uc = find_userctx_locked(id);
    if (!uc) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    for (int i = 0; i < P2_NP_WEBAPI_MAX_REQUESTS; i++)
        if (g_request[i].used && g_request[i].title_user_ctx == id)
            memset(&g_request[i], 0, sizeof(g_request[i]));
    memset(uc, 0, sizeof(*uc));
    pthread_mutex_unlock(&g_webapi_lock);
    return P2_NP_WEBAPI_OK;
}

/* sceNpWebApiCreateRequest(s32 titleUserCtxId, const char *pApiGroup, const char *pPath,
 *   OrbisNpWebApiHttpMethod method, const OrbisNpWebApiContentParameter *pContentParameter,
 *   s64 *pRequestId). */
static uint64_t h_webapi_create_request(uint64_t title_user_ctx, uint64_t api_group,
                                        uint64_t path, uint64_t method, uint64_t content,
                                        uint64_t out_id)
{
    int32_t ctx = (int32_t)(uint32_t)title_user_ctx;
    if (!api_group || !p2_hle_guest_pointer(api_group, 1))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (!path || !p2_hle_guest_pointer(path, 1))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (!out_id || !p2_hle_guest_writable(out_id, sizeof(int64_t)))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (method > 4u)
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (content && !p2_hle_guest_pointer(content, 0x18))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;

    char group[P2_NP_WEBAPI_MAX_API_GROUP];
    char pth[P2_NP_WEBAPI_MAX_PATH];
    if (!read_guest_string(api_group, group, sizeof(group)) ||
        !read_guest_string(path, pth, sizeof(pth)))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_webapi_lock);
    if (!find_userctx_locked(ctx)) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    int slot = -1;
    for (int i = 0; i < P2_NP_WEBAPI_MAX_REQUESTS; i++)
        if (!g_request[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    }
    if (++g_request_next <= 0 || (g_request_next >> 32) != 0)
        g_request_next = 1;
    int64_t req_id = ((int64_t)ctx << 32) | (g_request_next & 0xFFFFFFFFll);
    while (find_request_locked(req_id))
        req_id++;
    p2_webapi_request *r = &g_request[slot];
    memset(r, 0, sizeof(*r));
    r->used = 1;
    r->id = req_id;
    r->title_user_ctx = ctx;
    r->method = (int32_t)method;
    snprintf(r->api_group, sizeof(r->api_group), "%s", group);
    snprintf(r->path, sizeof(r->path), "%s", pth);
    if (content) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)content;
        uint64_t len = 0;
        int32_t type_ptr = 0;
        memcpy(&len, p + 0, 8);
        memcpy(&type_ptr, p + 8, 4);
        r->content_length = len;
        if (type_ptr && p2_hle_guest_pointer((uint64_t)(int64_t)type_ptr, 1)) {
            char ct[sizeof(r->content_type)];
            if (read_guest_string((uint64_t)(int64_t)type_ptr, ct, sizeof(ct)))
                snprintf(r->content_type, sizeof(r->content_type), "%s", ct);
        } else if (type_ptr) {
            r->used = 0;
            pthread_mutex_unlock(&g_webapi_lock);
            return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
        }
    }
    pthread_mutex_unlock(&g_webapi_lock);

    memcpy((void *)(uintptr_t)out_id, &req_id, sizeof(req_id));
    fprintf(stderr,
            "[hle] sceNpWebApiCreateRequest(ctx 0x%x, group \"%s\", path \"%s\", method %u) "
            "-> request 0x%llx\n",
            (unsigned)ctx, group, pth, (unsigned)method, (unsigned long long)req_id);
    return P2_NP_WEBAPI_OK;
}

static uint64_t h_webapi_delete_request(uint64_t request_id, uint64_t b, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_request *r = find_request_locked(id);
    if (!r) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    }
    memset(r, 0, sizeof(*r));
    pthread_mutex_unlock(&g_webapi_lock);
    return P2_NP_WEBAPI_OK;
}

/* sceNpWebApiSendRequest(s64 requestId, const void *pData, u64 dataSize).
 *
 * The honest PSN answer on this port: there is no authenticated PSN Web API
 * session (no OAuth bearer token / title credential), exactly the state shadPS4
 * models as `IsShadNetEnabled() == false` and answers with NOT_SIGNED_IN. The
 * guest's OrbisHttpTransaction treats a negative SendRequest result as a failed
 * request, logs "sceNpWebApiSendRequest failed" and records error -1. */
static uint64_t h_webapi_send_request(uint64_t request_id, uint64_t data, uint64_t size,
                                      uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    if (size && (!data || !p2_hle_guest_pointer(data, 1)))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_request *r = find_request_locked(id);
    if (!r) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    }
    r->sent = 1;
    r->http_status = 0;
    if (g_send_reports < 8) {
        g_send_reports++;
        fprintf(stderr,
                "[hle] sceNpWebApiSendRequest(request 0x%llx, group \"%s\", path \"%s\", "
                "%llu byte(s)) -> NOT_SIGNED_IN 0x%08x (no PSN session on this port)\n",
                (unsigned long long)id, r->api_group, r->path, (unsigned long long)size,
                P2_NP_WEBAPI_ERROR_NOT_SIGNED_IN);
    }
    pthread_mutex_unlock(&g_webapi_lock);
    return (uint64_t)(int64_t)(int32_t)P2_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
}

/* sceNpWebApiGetHttpStatusCode(s64 requestId, s32 *outStatusCode). A request that
 * never received a response has no HTTP status; the call still succeeds and
 * reports 0, which cannot be mistaken for a 2xx success by the guest's table. */
static uint64_t h_webapi_get_http_status(uint64_t request_id, uint64_t out_status, uint64_t c,
                                         uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    if (!out_status || !p2_hle_guest_writable(out_status, sizeof(int32_t)))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_webapi_lock);
    p2_webapi_request *r = find_request_locked(id);
    if (!r) {
        pthread_mutex_unlock(&g_webapi_lock);
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    }
    int32_t status = r->sent ? r->http_status : 0;
    pthread_mutex_unlock(&g_webapi_lock);
    memcpy((void *)(uintptr_t)out_status, &status, sizeof(status));
    return P2_NP_WEBAPI_OK;
}

/* sceNpWebApiReadData(s64 requestId, void *pData, u64 size): no response body
 * exists, so the read returns 0 bytes (EOF) without touching the caller's buffer. */
static uint64_t h_webapi_read_data(uint64_t request_id, uint64_t data, uint64_t size, uint64_t d,
                                   uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    if (!data || !size || !p2_hle_guest_writable(data, 1))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_webapi_lock);
    int ok = find_request_locked(id) != NULL;
    pthread_mutex_unlock(&g_webapi_lock);
    if (!ok)
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    return 0;
}

/* Header lookups: there is no response, so no field exists. The lookup succeeds
 * and reports an empty value / zero length, the same answer shadPS4's
 * getHttpResponseHeaderValueInternal gives for a missing header. */

static uint64_t h_webapi_get_header_value(uint64_t request_id, uint64_t field_name, uint64_t value,
                                          uint64_t value_size, uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    if (!field_name || !p2_hle_guest_pointer(field_name, 1) || !value || !value_size ||
        !p2_hle_guest_writable(value, 1))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_webapi_lock);
    int ok = find_request_locked(id) != NULL;
    pthread_mutex_unlock(&g_webapi_lock);
    if (!ok)
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    *(char *)(uintptr_t)value = '\0';
    return P2_NP_WEBAPI_OK;
}

static uint64_t h_webapi_get_header_length(uint64_t request_id, uint64_t field_name,
                                           uint64_t out_length, uint64_t d, uint64_t e,
                                           uint64_t f)
{
    (void)d; (void)e; (void)f;
    int64_t id = (int64_t)request_id;
    if (!field_name || !p2_hle_guest_pointer(field_name, 1))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    if (!out_length || !p2_hle_guest_writable(out_length, sizeof(uint64_t)))
        return P2_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_webapi_lock);
    int ok = find_request_locked(id) != NULL;
    pthread_mutex_unlock(&g_webapi_lock);
    if (!ok)
        return P2_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    uint64_t zero = 0;
    memcpy((void *)(uintptr_t)out_length, &zero, sizeof(zero));
    return P2_NP_WEBAPI_OK;
}

const p2_hle_export p2_hle_npwebapi[] = {
    {"libSceNpWebApi", 0x1B70272CD7510631ull, "sceNpWebApiInitialize", h_webapi_initialize},
    {"libSceNpWebApi", 0x6ACCF74ED22A185Full, "sceNpWebApiTerminate", h_webapi_terminate},
    {"libSceNpWebApi", 0xC7563BCA261293B7ull, "sceNpWebApiCreateContext",
     h_webapi_create_context},
    {"libSceNpWebApi", 0x5D48DDB124D36775ull, "sceNpWebApiDeleteContext",
     h_webapi_delete_context},
    {"libSceNpWebApi", 0xADD82CE59D4CC85Cull, "sceNpWebApiCreateRequest",
     h_webapi_create_request},
    {"libSceNpWebApi", 0x9E842095EBBE28B1ull, "sceNpWebApiDeleteRequest",
     h_webapi_delete_request},
    {"libSceNpWebApi", 0x9156CBE212F72BBCull, "sceNpWebApiSendRequest", h_webapi_send_request},
    {"libSceNpWebApi", 0x936D74A0A80FF346ull, "sceNpWebApiGetHttpStatusCode",
     h_webapi_get_http_status},
    {"libSceNpWebApi", 0x5702792F41E2820Dull, "sceNpWebApiGetHttpResponseHeaderValue",
     h_webapi_get_header_value},
    {"libSceNpWebApi", 0xEF8DD9CC4073955Full, "sceNpWebApiGetHttpResponseHeaderValueLength",
     h_webapi_get_header_length},
    {"libSceNpWebApi", 0x090B4F45217A0ECFull, "sceNpWebApiReadData", h_webapi_read_data},
    {NULL, 0, NULL, NULL},
};
