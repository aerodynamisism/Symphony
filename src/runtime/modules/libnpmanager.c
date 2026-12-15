/* libSceNpManager: a signed-in local user, its identity and the request API the
 * engine's per-frame pump drives.
 *
 * Measured (docs/BOOTLOG.md, 2026-12-09 (ks)): the app registers a state callback
 * (`sceNpRegisterStateCallback`, NID 0x55F45298F9A3F10F, one call from guest
 * 0x39dbfc), a plus-event callback (NID 0x1889880A787E6E80, one call from guest
 * 0x39db99), a title id (NID 0x11CEB7CB9F65F6DC, guest 0x39db5d), and then polls
 * `sceNpCheckCallback` (NID 0xDD997C05E3D387D6) 22,990 times in 30 s from guest
 * 0x39eb75 - the same pump the app driver runs after the user-event poll.
 *
 * Measured (docs/BOOTLOG.md, 2026-12-09 (av)): the value the state callback receives
 * is the whole front-end gate. The callback the guest registered (`0x4039de50`)
 * forwards `(userId, state)` to every listener, and the per-user apply `0x403aef20`
 * stores `OrbisProfileData+0xbc = 2` only for state 2 (SignedIn); that field is the
 * one condition the front-end creation body `0x402f7d80` tests. This port used to
 * answer SignedOut, which is honest for a host with no PSN session but leaves the
 * title's own front end unreachable.
 *
 * Measured (docs/BOOTLOG.md, 2026-12-09 (aw)): after the gate opens the profile
 * refresh `0x403b1460` (vtable slot 0x60) drives `sceNpCreateRequest`,
 * `sceNpCheckNpAvailability(reqId, &onlineId)`, `sceNpDeleteRequest` and
 * `sceNpGetParentalControlInfo`, and sets `OrbisProfileData+0xb0` bit 0 when the
 * availability check succeeds; the parent then waits instead of creating its screen.
 * Every one of those imports was unimplemented and answered 0, which is exactly the
 * class of defect this file avoids: a success answer that leaves the guest's state
 * untouched.
 *
 * The model implemented here is the reference's, with this host's one real user:
 * shadPS4 `np_manager.cpp` keeps a request table (`sceNpCreateRequest`, `GetRequest`,
 * `CompleteRequest`), returns `ORBIS_NP_ERROR_SIGNED_OUT` from its availability
 * check when the user is not signed in (`np_manager.cpp:222`), and resolves an
 * online id back to a user before checking (`np_manager.cpp:200`). This port has one
 * local user who is signed in to the network service, with an identity taken from the
 * host account name - the same account `sceUserServiceGetUserName` reports - so the
 * guest's own sign-in path (state callback, profile apply, online id, availability)
 * completes with real values instead of a zero answer. `P2_NP_STATE` still selects
 * the delivered state so the lever the earlier passes used keeps working.
 *
 * Layouts and error codes are the reference's (np_error.h, np_manager.h; GPL-2.0, read
 * for behaviour, see docs/REFERENCES.md): INVALID_ARGUMENT 0x80550003,
 * SIGNED_OUT 0x80550006, USER_NOT_FOUND 0x80550007. The callback is guest code and
 * runs with the calling guest thread's FS base through `p2_hle_call_guest4`, exactly
 * as libSceNetCtl's check-callback pump does.
 */
#include "runtime/modules.h"

#include <pwd.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define P2_NP_OK 0ull
#define P2_NP_ERROR_INVALID_ARGUMENT 0x80550003ull
#define P2_NP_ERROR_SIGNED_OUT 0x80550006ull
#define P2_NP_ERROR_USER_NOT_FOUND 0x80550007ull
#define P2_NP_ERROR_CALLBACK_ALREADY_REGISTERED 0x80550008ull

/* OrbisNpState (np_manager.h): NotSignedUp 0, SignedOut 1, SignedIn 2. */
#define P2_NP_STATE_SIGNED_OUT 1u
#define P2_NP_STATE_SIGNED_IN 2u
/* The one logged-in user, the id libSceUserService reports (libuserservice.c). */
#define P2_NP_USER_ID 1
#define P2_NP_USER_ID_INVALID (-1)

/* OrbisNpId = OrbisNpOnlineId { char data[16]; s8 term; s8 dummy[3] } + opt[8] +
 * reserved[8] = 36 bytes; OrbisNpOnlineId on its own is 20 (np_types.h). */
#define P2_NP_ID_SIZE 36
#define P2_NP_ONLINE_ID_SIZE 20

typedef struct {
    uint64_t fn;
    uint64_t userdata;
} p2_np_callback;

static p2_np_callback g_state_callback;
static p2_np_callback g_plus_callback;
static int g_state_delivered;   /* the state has been delivered at least once */
static int g_state_last;        /* the value of the last delivery */
static int g_delivering;

/* Sign-in is a *transition*, not a constant. On a console the user is not signed in when the app
 * starts polling and signs in a few seconds later, so the app sees SignedOut and then SignedIn; the
 * app's own per-user apply `0x403aef20` stores `OrbisProfileData+0xbc = 2` for state 2 and that
 * transition is what drives the profile refresh `0x403b1460` (which sets `+0xb0` bit 0, the App's
 * message-pump gate). Measured 2026-12-14 (lm): delivering a constant SignedIn from the first poll
 * left `+0xb0` at 0 and the guest never ran the refresh, and repeating the same value did not help
 * because a delivery that does not change the state is not a transition. This model keeps the
 * transition and `P2_NP_STATE` still overrides the final value. */
static uint64_t g_signin_at_us;
static int g_signin_at_set;

static uint64_t np_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* How long after the first poll the user finishes signing in: `P2_NP_SIGNIN_MS`, default 3000. */
static uint64_t np_signin_delay_us(void)
{
    const char *e = getenv("P2_NP_SIGNIN_MS");
    const int ms = (e && *e) ? atoi(e) : 3000;
    return (uint64_t)(ms < 0 ? 0 : ms) * 1000ull;
}

/* The state this port delivers: `OrbisNpState` 2 (SignedIn) by default, because this
 * port presents one local user who is signed in to the network service. `P2_NP_STATE`
 * overrides it (0 NotSignedUp, 1 SignedOut) so the lever the earlier passes used still
 * works, and it is the value the guest's own gate reads. */
static unsigned np_state(void)
{
    /* Until the sign-in completes the user is SignedOut (1), which is the state a console reports
     * while its login is still running. The transition to SignedIn is delivered once, when it
     * happens, and never padded with silent repeats. */
    {
        const uint64_t now = np_mono_us();
        if (!g_signin_at_set) {
            g_signin_at_set = 1;
            g_signin_at_us = now + np_signin_delay_us();
        }
        if (now < g_signin_at_us)
            return P2_NP_STATE_SIGNED_OUT;
    }
    /* Read every call, not once: the tests switch the lever inside one process, and a
     * cached value would make `P2_NP_STATE` a build-time choice instead of a lever.
     * getenv is a short list scan and this runs at the guest's poll rate (about 800
     * calls a second), which is nothing against the frame budget. */
    const char *e = getenv("P2_NP_STATE");
    int v = (e && *e) ? atoi(e) : (int)P2_NP_STATE_SIGNED_IN;
    if (v < 0 || v > 2)
        v = (int)P2_NP_STATE_SIGNED_IN;
    return (unsigned)v;
}

static int np_signed_in(void)
{
    return np_state() == P2_NP_STATE_SIGNED_IN;
}

static void np_online_id(unsigned char out[P2_NP_ONLINE_ID_SIZE]);

int p2_np_signed_in(void)
{
    return np_signed_in();
}

void p2_np_online_id_current(unsigned char out[20])
{
    np_online_id(out);
}

/* The online id of this host's user: the account's name, upper case, at most 16
 * characters, NUL-terminated with a terminator of -1 - the layout `OrbisNpOnlineId`
 * uses (`char data[16]; s8 term; s8 dummy[3]`). It is the same account
 * `sceUserServiceGetUserName` reports, so the two libraries agree about who is
 * playing, and the availability check below can resolve it back to the user.
 */
static void np_online_id(unsigned char out[P2_NP_ONLINE_ID_SIZE])
{
    memset(out, 0, P2_NP_ONLINE_ID_SIZE);
    const char *name = getenv("USER");
    if (!name || !*name)
        name = getenv("LOGNAME");
    struct passwd *pw = name ? getpwuid(getuid()) : NULL;
    if (pw && pw->pw_name && pw->pw_name[0])
        name = pw->pw_name;
    if (!name || !*name)
        name = "player";
    size_t i = 0;
    for (; i < 15 && name[i]; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        out[i] = (unsigned char)c;
    }
    out[i] = 0;
    out[16] = 0xff; /* term = -1: the string ends here */
}

static int np_online_id_matches(const unsigned char *in)
{
    unsigned char mine[P2_NP_ONLINE_ID_SIZE];
    np_online_id(mine);
    return memcmp(in, mine, 16) == 0;
}

/* ---- the request table (shadPS4 np_manager.cpp: CreateNpRequest/GetRequest) ----
 * `sceNpCreateRequest` hands out a small positive id, `sceNpDeleteRequest` retires it,
 * and the checks reject an id that was never created. Keeping the table matters: the
 * guest passes the id straight back, and an answer of 0 for every id hides which call
 * failed.
 */
#define P2_NP_REQUESTS 8
static int g_np_request[P2_NP_REQUESTS];
static int g_np_request_next;

static int np_request_valid(int id)
{
    for (int i = 0; i < P2_NP_REQUESTS; i++)
        if (g_np_request[i] == id)
            return 1;
    return 0;
}

/* Deliver the state once per registration. Re-entrancy matters: the callback is guest
 * code and may call `sceNpCheckCallback` again from inside its own delivery. */
static void np_deliver_state(void)
{
    const unsigned state = np_state();
    if (!g_state_callback.fn || g_delivering)
        return;
    /* The reference's delivery point is the app's poll and its trigger is a change of state: a
     * repeat of the same value is not an event and the app's apply ignores it (measured (lm): 60
     * repeats of SignedIn produced no profile refresh). */
    if (g_state_delivered && (int)state == g_state_last)
        return;
    g_delivering = 1;
    g_state_delivered = 1;
    g_state_last = (int)state;
    fprintf(stderr, "[hle] sceNpCheckCallback delivers state %u for user %d to 0x%llx\n",
            state, P2_NP_USER_ID, (unsigned long long)g_state_callback.fn);
    p2_hle_call_guest4(g_state_callback.fn, (uint64_t)P2_NP_USER_ID, (uint64_t)state,
                       0 /* this port hands the identity out through sceNpGetNpId */,
                       g_state_callback.userdata);
    g_delivering = 0;
}

/* sceNpRegisterStateCallback(OrbisNpStateCallback callback, void *userdata), NID
 * 0x55F45298F9A3F10F: one callback per process, and a second registration is the
 * reference's CALLBACK_ALREADY_REGISTERED rather than a silent overwrite. */
static uint64_t h_register_state_callback(uint64_t callback, uint64_t userdata, uint64_t c,
                                          uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!callback)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (g_state_callback.fn)
        return P2_NP_ERROR_CALLBACK_ALREADY_REGISTERED;
    g_state_callback.fn = callback;
    g_state_callback.userdata = userdata;
    g_state_delivered = 0;
    g_state_last = -1;
    fprintf(stderr, "[hle] sceNpRegisterStateCallback(0x%llx, 0x%llx)\n",
            (unsigned long long)callback, (unsigned long long)userdata);
    /* A registration that arrives after the state has already changed would otherwise wait for the
     * next change, which a one-user console never produces: the callback's contract is the state, not
     * a delta. Deliver the current state to the registering thread, which is neither the title's NP
     * poll (see `p2_np_deliver_pending`) nor a nested call. */
    fprintf(stderr, "[hle] sceNpRegisterStateCallback delivers the current state to the new registration\n");
    np_deliver_state();
    return P2_NP_OK;
}

/* sceNpRegisterPlusEventCallback(callback, userdata), NID 0x1889880A787E6E80: the
 * plus (subscription) event queue. No subscription event exists on this port - the
 * callback is stored and never invoked, which is the truthful model of a console
 * whose user has no PS Plus entitlement change pending. */
static uint64_t h_register_plus_event_callback(uint64_t callback, uint64_t userdata, uint64_t c,
                                               uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!callback)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (g_plus_callback.fn)
        return P2_NP_ERROR_CALLBACK_ALREADY_REGISTERED;
    g_plus_callback.fn = callback;
    g_plus_callback.userdata = userdata;
    return P2_NP_OK;
}

/* The delivery point is *not* `sceNpCheckCallback`. On a console the manager invokes the registered
 * callback from its own thread, outside the title's NP poll; the title's wrapper `0x4039de50` walks a
 * listener vector at `[userdata+0x50]..[userdata+0x58]` in 0x30-byte records, and delivering nested
 * inside the title's own poll leaves that walk with a zero count - measured 2026-12-14 (nz):
 * `code count 2 at 0x4039de50` with `rdi=0x1 rsi=0x2`, yet `0 hit(s) at guest 0x3af0e0`, the
 * per-user `SignedOut` arm that requests the network privileges. The status read a title makes from
 * its frame thread (`sceSystemServiceGetStatus`) is the port's equivalent of the manager's own
 * thread, so that is where the pending state is delivered. */
void p2_np_deliver_pending(void)
{
    np_deliver_state();
}

/* sceNpCheckCallback(void), NID 0xDD997C05E3D387D6: the app's poll. It only advances the state
 * machine (`np_state` reads the clock); the callback itself is delivered by
 * `p2_np_deliver_pending`, from the title's frame thread. */
static uint64_t h_check_callback(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    (void)np_state();
    return P2_NP_OK;
}

/* sceNpCreateRequest(): a small positive request id, as the reference's request table
 * hands out (np_manager.cpp:182 -> CreateNpRequest). */
static uint64_t h_create_request(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    for (int i = 0; i < P2_NP_REQUESTS; i++) {
        const int id = ++g_np_request_next;
        if (!np_request_valid(id)) {
            g_np_request[i] = id;
            return (uint64_t)(unsigned)id;
        }
    }
    return P2_NP_ERROR_INVALID_ARGUMENT;
}

/* sceNpDeleteRequest(reqId): retires an id this process created. */
static uint64_t h_delete_request(uint64_t req, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    const int id = (int)(uint32_t)req;
    for (int i = 0; i < P2_NP_REQUESTS; i++)
        if (g_np_request[i] == id) {
            g_np_request[i] = 0;
            return P2_NP_OK;
        }
    return P2_NP_ERROR_INVALID_ARGUMENT;
}

/* sceNpCheckNpAvailability(s32 reqId, const OrbisNpOnlineId *onlineId), NID
 * 0xDABB059A519695E4: the reference resolves the online id to a user and then reports
 * that user's availability (`np_manager.cpp:200`). Here there is one user, and the id
 * of the host account resolves to it; a different id is USER_NOT_FOUND, exactly as the
 * reference answers. This is the call whose success sets `OrbisProfileData+0xb0` bit 0
 * (0x403b154a), so its answer decides the parent's progress. */
static uint64_t h_check_availability(uint64_t req, uint64_t online_id, uint64_t c, uint64_t d,
                                     uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!np_request_valid((int)(uint32_t)req))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!online_id || !p2_hle_guest_pointer(online_id, P2_NP_ONLINE_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!np_signed_in())
        return P2_NP_ERROR_SIGNED_OUT;
    if (!np_online_id_matches((const unsigned char *)(uintptr_t)online_id))
        return P2_NP_ERROR_USER_NOT_FOUND;
    return P2_NP_OK;
}

/* sceNpGetParentalControlInfo(userId, age, ...): no parental controls are configured
 * on this host, so the reference's "no restriction" answer is 0 with the flags the
 * caller passes zeroed. NID 0x8A5C0B338CCE9AEE. */
static uint64_t h_get_parental_control(uint64_t user, uint64_t age, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)age; (void)e; (void)f;
    if ((int32_t)user == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (c && p2_hle_guest_writable(c, 1))
        *(unsigned char *)(uintptr_t)c = 0;
    if (d && p2_hle_guest_writable(d, 1))
        *(unsigned char *)(uintptr_t)d = 0;
    return P2_NP_OK;
}

/* sceNpCheckPlus(userId, ...): the user has no PS Plus entitlement, and the reference
 * reports that as a successful "not a member" answer with a zero flag. NID
 * 0xAFA33260992BCB3F. */
static uint64_t h_check_plus(uint64_t user, uint64_t out, uint64_t c, uint64_t d, uint64_t e,
                             uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if ((int32_t)user == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (out && p2_hle_guest_writable(out, 4))
        *(int32_t *)(uintptr_t)out = 0;
    return P2_NP_OK;
}

/* sceNpSetNpTitleId(const OrbisNpTitleId *titleId, const OrbisNpTitleSecret *titleSecret),
 * NID 0x11CEB7CB9F65F6DC. Both arguments are POINTERS, which this port had wrong: it read the
 * second register as a size and refused the call with 0x80550003 whenever that register did not
 * look like a length. The guest passes `(titleId = rbx+0x197, titleSecret = *(rbx+0x1a8))` at
 * `0x4039db4a`-`0x4039db58`, and the second value is a constant in the image (0x40c040fc), not a
 * size - which is what a 128-byte secret block looks like. Kyty
 * `source/emulator/src/Network.cpp:1510` and Ryty
 * `core/libs/prx/libSceNpManager/Export.cpp:204` both declare
 * `sceNpSetNpTitleId(const NpTitleId*, const NpTitleSecret*)`; Kyty's `NpTitleId` is
 * `char id[13]` + `uint8_t padding[3]` = 16 bytes and its `NpTitleSecret` is `uint8_t data[128]`
 * (`Network.cpp:1447`-`1455`). Both are readable pointers or the call fails; the platform reads
 * them, so a valid pair returns 0. */
#define P2_NP_TITLE_ID_SIZE 16u
#define P2_NP_TITLE_SECRET_SIZE 128u
static uint64_t h_set_np_title_id(uint64_t title_id, uint64_t title_secret, uint64_t c, uint64_t d,
                                  uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!title_id || !p2_hle_guest_pointer(title_id, P2_NP_TITLE_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!title_secret || !p2_hle_guest_pointer(title_secret, P2_NP_TITLE_SECRET_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    return P2_NP_OK;
}

/* sceNpGetNpId(OrbisUserServiceUserId userId, OrbisNpId *npId), NID
 * 0xA7FA3BE029E83736. The guest calls this from the mode-2 branch of the per-user apply
 * (`0x403af081` with `rsi = OrbisProfileData+0x68`), so the buffer it fills is the
 * profile's own NpId. A signed-in user gets its identity; a signed-out one gets the
 * reference's SIGNED_OUT and keeps its buffer untouched. */
static uint64_t h_get_np_id(uint64_t user_id, uint64_t np_id, uint64_t c, uint64_t d, uint64_t e,
                            uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if ((int32_t)user_id == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT; /* FW 9.00+ behaviour, np_manager.cpp */
    if (!np_id || !p2_hle_guest_writable(np_id, P2_NP_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!np_signed_in())
        return P2_NP_ERROR_SIGNED_OUT;
    unsigned char id[P2_NP_ID_SIZE];
    memset(id, 0, sizeof(id));
    np_online_id(id);
    memcpy((void *)(uintptr_t)np_id, id, sizeof(id));
    return P2_NP_OK;
}

/* sceNpGetOnlineId(userId, OrbisNpOnlineId *onlineId), NID 0x5C39DC5D02095129: the same
 * identity without the optional blocks. The profile refresh `0x403b1460` passes this
 * buffer to `sceNpCheckNpAvailability`, so it has to hold the real id or the check can
 * never resolve the user. */
static uint64_t h_get_online_id(uint64_t user_id, uint64_t online_id, uint64_t c, uint64_t d,
                                uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if ((int32_t)user_id == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!online_id || !p2_hle_guest_writable(online_id, P2_NP_ONLINE_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!np_signed_in())
        return P2_NP_ERROR_SIGNED_OUT;
    unsigned char id[P2_NP_ONLINE_ID_SIZE];
    np_online_id(id);
    memcpy((void *)(uintptr_t)online_id, id, sizeof(id));
    return P2_NP_OK;
}

/* The four NpManager exports this image imports that the port answered through the
 * unimplemented-import path (measured 2026-12-14 (nr): `P2_IMPORT_TRACE=libSceNpManager`
 * -> `missing: Gaxrp3EWY-M mjjTXh+NHWY xViqJdDgKl0 A2CQ3kgSopQ`). Names and answers are
 * the references', not guesses:
 *   - GPCS4 `SceModules/SceNpManager/sce_npmanager_export.cpp:27,30,31,21` names
 *     `sceNpSetContentRestriction` (0x036090DE4812A294), `sceNpUnregisterPlusEventCallback`
 *     (0xC558AA25D0E02A5D), `sceNpUnregisterStateCallback` (0x9A38D35E1F8D1D66) and
 *     `sceNpNotifyPlusFeature` (0x19AC6BA7711663F3).
 *   - RyGT `core/libs/prx/libSceNpManager/Export.cpp`: `sceNpSetContentRestriction` returns
 *     0 (`:250`), `sceNpUnregisterStateCallback` clears the stored callback and returns 0
 *     (`:288`), `sceNpUnregisterPlusEventCallback` returns 0 (`:296`), and the plus/notification
 *     export returns 0 (`sceNpNotifyPremiumFeature`, `:270`).
 *
 * The unregister is the one with behaviour behind it: this port delivers the sign-in state
 * from `sceNpCheckCallback` to whatever callback it stored, so a title that unregisters and
 * then keeps polling must not have the old pointer called - after the change the port's own
 * registration state is what decides, exactly as the reference does. The other three have no
 * state in this port (there is no content restriction to apply and no plus event to send), so
 * answering 0 is the API's own "done", not a placeholder. */
static uint64_t h_unregister_state_callback(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                            uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    g_state_callback.fn = 0;
    g_state_callback.userdata = 0;
    g_state_delivered = 0;
    fprintf(stderr, "[hle] sceNpUnregisterStateCallback: the state callback is cleared\n");
    return 0;
}

static uint64_t h_unregister_plus_event_callback(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                                 uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    g_plus_callback.fn = 0;
    g_plus_callback.userdata = 0;
    return 0;
}

static uint64_t h_notify_plus_feature(uint64_t param, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)param; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

static uint64_t h_set_content_restriction(uint64_t restriction, uint64_t b, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)restriction; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

const p2_hle_export p2_hle_npmanager[] = {
    {"libSceNpManager", 0x55F45298F9A3F10Full, "sceNpRegisterStateCallback",
     h_register_state_callback},
    {"libSceNpManager", 0x1889880A787E6E80ull, "sceNpRegisterPlusEventCallback",
     h_register_plus_event_callback},
    {"libSceNpManager", 0xDD997C05E3D387D6ull, "sceNpCheckCallback", h_check_callback},
    {"libSceNpManager", 0x9A38D35E1F8D1D66ull, "sceNpUnregisterStateCallback",
     h_unregister_state_callback},
    {"libSceNpManager", 0xC558AA25D0E02A5Dull, "sceNpUnregisterPlusEventCallback",
     h_unregister_plus_event_callback},
    {"libSceNpManager", 0x036090DE4812A294ull, "sceNpSetContentRestriction",
     h_set_content_restriction},
    {"libSceNpManager", 0x19AC6BA7711663F3ull, "sceNpNotifyPlusFeature", h_notify_plus_feature},
    {"libSceNpManager", 0x11CEB7CB9F65F6DCull, "sceNpSetNpTitleId", h_set_np_title_id},
    {"libSceNpManager", 0xA7FA3BE029E83736ull, "sceNpGetNpId", h_get_np_id},
    {"libSceNpManager", 0x5C39DC5D02095129ull, "sceNpGetOnlineId", h_get_online_id},
    {"libSceNpManager", 0x1A92D00CD28809A7ull, "sceNpCreateRequest", h_create_request},
    {"libSceNpManager", 0x4BB4139FBD8FAC3Cull, "sceNpDeleteRequest", h_delete_request},
    {"libSceNpManager", 0xDABB059A519695E4ull, "sceNpCheckNpAvailability", h_check_availability},
    {"libSceNpManager", 0x8A5C0B338CCE9AEEull, "sceNpGetParentalControlInfo",
     h_get_parental_control},
    {"libSceNpManager", 0xAFA33260992BCB3Full, "sceNpCheckPlus", h_check_plus},

    {NULL, 0, NULL, NULL},
};
