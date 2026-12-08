/* libSceUserService: the logged-in player the engine names and colours.
 *
 * The game imports six exports (the stub table): Initialize, Terminate, GetEvent,
 * GetLoginUserIdList, GetUserName and GetUserColor. This port has exactly one
 * user - the one playing - so:
 *   - GetLoginUserIdList writes one logged-in id at index 0 and ORBIS_USER_SERVICE_
 *     USER_ID_INVALID (-1) into the other three slots of the 4-slot list. Measured
 *     (docs/BOOTLOG.md): the game reads this list and then calls GetUserName and
 *     GetUserColor with the id it got; before this module existed the list stayed
 *     unwritten and those calls received whatever the stack held, which is why the
 *     measured first argument was not a plausible user id.
 *   - GetUserName writes the host's account name (getpwuid, $USER, then "player"),
 *     truncated to the caller's size. The id is not validated: with one user there
 *     is no second answer the guest could be asking for.
 *   - GetEvent raises the service's one `Login` event for that user, armed when
 *     Initialize runs, and reports ORBIS_USER_SERVICE_ERROR_NO_EVENT afterwards. The
 *     guest polls this from guest 0x39eb69 and ignores the empty answer (1200+
 *     polls in 20 s after consuming the event), so the event was measured to be
 *     consumed but not to gate the draw list.
 *
 * Error values and the struct layouts are shadPS4's userservice.h /
 * userservice_error.h (GPL-2.0; docs/REFERENCES.md); the observed call shapes are
 * the guest's (docs/MODULES.md).
 */
#include "runtime/modules.h"
#include "runtime/user_event.h"

extern uint64_t p2_guest_active_caller(void);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pwd.h>
#include <sys/types.h>

#define P2_USER_ID 1 /* the one logged-in user, shadPS4's default id */
#define P2_USER_ID_INVALID (-1)
#define P2_USER_LIST_SIZE 16 /* 4 slots of s32 (ORBIS_USER_SERVICE_MAX_LOGIN_USERS) */
#define P2_USER_COLOR_SIZE 4 /* OrbisUserServiceUserColor is an s32 enum */

#define P2_USER_ERROR_INVALID_ARGUMENT 0x80960005ull
#define P2_USER_ERROR_NO_EVENT 0x80960007ull

static p2_user_event_queue g_user_events;

/* sceUserServiceInitialize(): the service is in-process here. */
static uint64_t h_user_initialize(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                  uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* One `Login` event for the one user, armed once: this is the event the guest's
     * polling loop is waiting for, and on hardware it is raised at service start. */
    p2_user_event_arm(&g_user_events, P2_USER_EVENT_LOGIN, P2_USER_ID);
    fprintf(stderr, "[hle] sceUserServiceInitialize (one Login event queued for user %d)\n",
            P2_USER_ID);
    return 0;
}

static uint64_t h_user_terminate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;
}

/* sceUserServiceGetEvent(OrbisUserServiceEvent *event): pops the one armed event,
 * `Login` for the single user, then reports the API's "queue empty" error. The guest
 * polls this in a tight loop from guest 0x39eb69 until it receives the event, which is
 * why an always-empty queue left it on a black screen. */
static uint64_t h_user_get_event(uint64_t event, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!event || !p2_hle_guest_writable(event, 8))
        return P2_USER_ERROR_INVALID_ARGUMENT;
    p2_user_event ev;
    if (!p2_user_event_pop(&g_user_events, &ev)) {
        /* P2_USER_POLL: how often, and from where, the guest keeps polling after the
         * event was consumed. That rate is what says whether the event gated anything. */
        static int poll_on = -1;
        static unsigned long empty;
        if (poll_on < 0) {
            const char *v = getenv("P2_USER_POLL");
            poll_on = v && v[0] && v[0] != '0';
        }
        empty++;
        if (poll_on && (empty <= 3ul || empty % 600ul == 0ul))
            fprintf(stderr, "[user] GetEvent empty #%lu, guest 0x%llx\n", empty,
                    (unsigned long long)p2_guest_active_caller());
        return P2_USER_ERROR_NO_EVENT;
    }
    int32_t *words = (int32_t *)(uintptr_t)event;
    words[0] = ev.event;
    words[1] = ev.user_id;
    fprintf(stderr, "[hle] sceUserServiceGetEvent -> {%d, %d} (guest 0x%llx)\n", ev.event,
            ev.user_id, (unsigned long long)p2_guest_active_caller());
    return 0;
}

/* sceUserServiceGetLoginUserIdList(OrbisUserServiceLoginUserIdList *list) */
static uint64_t h_user_get_login_list(uint64_t list, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!list || !p2_hle_guest_writable(list, P2_USER_LIST_SIZE))
        return P2_USER_ERROR_INVALID_ARGUMENT;
    int32_t *ids = (int32_t *)(uintptr_t)list;
    ids[0] = P2_USER_ID;
    ids[1] = ids[2] = ids[3] = P2_USER_ID_INVALID;
    fprintf(stderr, "[hle] sceUserServiceGetLoginUserIdList -> [1, -, -, -]\n");
    return 0;
}

/* The name of the user playing on this host: the account's real name, its login,
 * then a neutral fallback. */
static const char *host_user_name(void)
{
    static char name[64];
    if (name[0])
        return name;
    const char *env = getenv("USER");
    if (!env || !env[0])
        env = getenv("LOGNAME");
    struct passwd *pw = env ? getpwnam(env) : NULL;
    if (pw && pw->pw_gecos && pw->pw_gecos[0]) {
        /* gecos is "Full Name,office,..."; the game wants the name only. */
        size_t i = 0;
        for (; i + 1 < sizeof(name) && pw->pw_gecos[i] && pw->pw_gecos[i] != ','; i++)
            name[i] = pw->pw_gecos[i];
        if (i)
            name[i] = '\0';
        return name;
    }
    if (pw && pw->pw_name && pw->pw_name[0]) {
        snprintf(name, sizeof(name), "%s", pw->pw_name);
        return name;
    }
    snprintf(name, sizeof(name), "%s", env && env[0] ? env : "player");
    return name;
}

/* sceUserServiceGetUserName(SceUserServiceUserId userId, char *user_name, size_t size) */
static uint64_t h_user_get_name(uint64_t user, uint64_t buf, uint64_t size, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)user; (void)d; (void)e; (void)f;
    if (!buf || !size || !p2_hle_guest_writable(buf, 1))
        return P2_USER_ERROR_INVALID_ARGUMENT;
    const char *name = host_user_name();
    size_t len = strlen(name);
    if (len >= size)
        len = size - 1; /* truncate, NUL-terminate: what the PS4 libc does */
    memcpy((void *)(uintptr_t)buf, name, len);
    ((char *)(uintptr_t)buf)[len] = '\0';
    fprintf(stderr, "[hle] sceUserServiceGetUserName -> \"%s\"\n", name);
    return 0;
}

/* sceUserServiceGetUserColor(SceUserServiceUserId userId, OrbisUserServiceUserColor *color):
 * colour 0 (the first of the four user colours). */
static uint64_t h_user_get_color(uint64_t user, uint64_t color, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)user; (void)c; (void)d; (void)e; (void)f;
    if (!color || !p2_hle_guest_writable(color, P2_USER_COLOR_SIZE))
        return P2_USER_ERROR_INVALID_ARGUMENT;
    *(int32_t *)(uintptr_t)color = 0;
    return 0;
}

const p2_hle_export p2_hle_userservice[] = {
    {"libSceUserService", 0x8F760CBB531534DAull, "sceUserServiceInitialize", h_user_initialize},
    {"libSceUserService", 0x6F01634BE6D7F660ull, "sceUserServiceTerminate", h_user_terminate},
    {"libSceUserService", 0xC87D7B43A356B558ull, "sceUserServiceGetEvent", h_user_get_event},
    {"libSceUserService", 0x7CF87298A36F2BF0ull, "sceUserServiceGetLoginUserIdList",
     h_user_get_login_list},
    {"libSceUserService", 0xD71C5C3221AED9FAull, "sceUserServiceGetUserName", h_user_get_name},
    {"libSceUserService", 0x954A2AC1342EE06Aull, "sceUserServiceGetUserColor", h_user_get_color},

    {NULL, 0, NULL, NULL},
};
