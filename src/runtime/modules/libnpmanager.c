/* libSceNpManager: the PlayStation Network state the engine's per-frame pump polls.
 *
 * Measured (docs/BOOTLOG.md, 2026-12-09 (ks)): the app registers a state callback
 * (`sceNpRegisterStateCallback`, NID 0x55F45298F9A3F10F, one call from guest
 * 0x39dbfc), a plus-event callback (NID 0x1889880A787E6E80, one call from guest
 * 0x39db99), a title id (NID 0x11CEB7CB9F65F6DC, guest 0x39db5d), and then polls
 * **`sceNpCheckCallback` (NID 0xDD997C05E3D387D6) 22,990 times in 30 s** from guest
 * 0x39eb75 — the same pump the app driver runs after the user-event poll. Every one
 * of those exports was unimplemented, so each registration answered 0 (\"registered\")
 * without storing anything and every poll answered 0 without delivering anything.
 * That is the same class of defect as `sceSystemServiceGetStatus` in (dx): a success
 * answer that leaves the guest's own state untouched, so the engine waits for a
 * notification the port never sends.
 *
 * What is implemented here is the reference's own delivery model, not a new one
 * (shadPS4 `np_manager.cpp`: `sceNpRegisterStateCallback` stores one legacy
 * callback, a duplicate registration answers CALLBACK_ALREADY_REGISTERED, and
 * `sceNpCheckCallback` is the single delivery path for queued state events, run on
 * the game's own thread). The state this port can honestly report is **signed out**:
 * there is no PSN session, no NP transport and no account on this machine, so the
 * user's NP state is SignedOut (enum value 1) and the event carries no `OrbisNpId`
 * (`has_np_id == 0` in the reference's pending event, i.e. a null pointer).
 * A signed-out event is delivered once per registration, because that is the API's
 * answer to \"what is this user's state\" — inventing SignedIn would give the engine a
 * network identity that does not exist. `sceNpGetNpId`/`sceNpGetOnlineId` answer the
 * reference's signed-out error for the same reason.
 *
 * Layouts and error codes are the reference's (np_types.h, np_error.h; GPL-2.0, read
 * for behaviour, see docs/REFERENCES.md). The callback is guest code and runs with
 * the calling guest thread's FS base through `p2_hle_call_guest4`, exactly as
 * libSceNetCtl's check-callback pump does.
 */
#include "runtime/modules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P2_NP_OK 0ull
#define P2_NP_ERROR_INVALID_ARGUMENT 0x80550003ull
#define P2_NP_ERROR_SIGNED_OUT 0x80550006ull
#define P2_NP_ERROR_CALLBACK_ALREADY_REGISTERED 0x80550008ull

/* OrbisNpState (np_manager.h): NotSignedUp 0, SignedOut 1, SignedIn 2. */
#define P2_NP_STATE_SIGNED_OUT 1u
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
static int g_state_delivered;
static int g_delivering;

/* The state this port delivers: `OrbisNpState` 1 (SignedOut) by default, because this
 * host has no PSN session, no NP transport and no account. `P2_NP_STATE` overrides it
 * for the measurement recorded in docs/BOOTLOG.md (av): the guest's NP state callback
 * `0x4039de50` forwards the value as the per-user "mode" to every listener, and the
 * per-user apply `0x403aef20` stores `OrbisProfileData+0xbc = 2` only for SignedIn (2),
 * which is the single condition the front-end creation body `0x402f7d80` tests. */
static unsigned np_state(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_NP_STATE");
        v = (e && *e) ? atoi(e) : (int)P2_NP_STATE_SIGNED_OUT;
        if (v < 0 || v > 2)
            v = (int)P2_NP_STATE_SIGNED_OUT;
    }
    return (unsigned)v;
}

/* Deliver the state once. Re-entrancy matters: the callback is guest code and may
 * call `sceNpCheckCallback` again from inside its own delivery. */
static void np_deliver_state(void)
{
    if (!g_state_callback.fn || g_state_delivered || g_delivering)
        return;
    g_delivering = 1;
    g_state_delivered = 1;
    fprintf(stderr, "[hle] sceNpCheckCallback delivers state %u for user %d to 0x%llx\n",
            np_state(), P2_NP_USER_ID, (unsigned long long)g_state_callback.fn);
    p2_hle_call_guest4(g_state_callback.fn, (uint64_t)P2_NP_USER_ID, (uint64_t)np_state(),
                       0 /* this port has no OrbisNpId */, g_state_callback.userdata);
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
    fprintf(stderr, "[hle] sceNpRegisterStateCallback(0x%llx, 0x%llx)\n",
            (unsigned long long)callback, (unsigned long long)userdata);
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

/* sceNpCheckCallback(void), NID 0xDD997C05E3D387D6: the app's poll and the API's
 * single delivery point. This is the call the guest makes 766 times a second, and
 * before this file existed it answered 0 without ever delivering anything. */
static uint64_t h_check_callback(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    np_deliver_state();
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
 * 0xA7FA3BE029E83736. Without a PSN session there is no NpId to hand out, so this is
 * the reference's SIGNED_OUT path and the caller's buffer is left untouched (the
 * previous behaviour, 0 = success with an unwritten buffer, handed the guest
 * whatever its stack held as an account handle). */
static uint64_t h_get_np_id(uint64_t user_id, uint64_t np_id, uint64_t c, uint64_t d, uint64_t e,
                            uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if ((int32_t)user_id == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT; /* FW 9.00+ behaviour, np_manager.cpp */
    if (!np_id || !p2_hle_guest_writable(np_id, P2_NP_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    return P2_NP_ERROR_SIGNED_OUT;
}

/* sceNpGetOnlineId(userId, OrbisNpOnlineId *onlineId), NID 0x5C39DC5D02095129: the
 * same signed-out answer, for the same measured reason. */
static uint64_t h_get_online_id(uint64_t user_id, uint64_t online_id, uint64_t c, uint64_t d,
                                uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if ((int32_t)user_id == P2_NP_USER_ID_INVALID)
        return P2_NP_ERROR_INVALID_ARGUMENT;
    if (!online_id || !p2_hle_guest_writable(online_id, P2_NP_ONLINE_ID_SIZE))
        return P2_NP_ERROR_INVALID_ARGUMENT;
    return P2_NP_ERROR_SIGNED_OUT;
}

const p2_hle_export p2_hle_npmanager[] = {
    {"libSceNpManager", 0x55F45298F9A3F10Full, "sceNpRegisterStateCallback",
     h_register_state_callback},
    {"libSceNpManager", 0x1889880A787E6E80ull, "sceNpRegisterPlusEventCallback",
     h_register_plus_event_callback},
    {"libSceNpManager", 0xDD997C05E3D387D6ull, "sceNpCheckCallback", h_check_callback},
    {"libSceNpManager", 0x11CEB7CB9F65F6DCull, "sceNpSetNpTitleId", h_set_np_title_id},
    {"libSceNpManager", 0xA7FA3BE029E83736ull, "sceNpGetNpId", h_get_np_id},
    {"libSceNpManager", 0x5C39DC5D02095129ull, "sceNpGetOnlineId", h_get_online_id},

    {NULL, 0, NULL, NULL},
};
