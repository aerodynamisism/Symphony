/* The libSceUserService event queue.
 *
 * On a real PS4 the service raises one `Login` event per user when the application
 * starts, and the game polls `sceUserServiceGetEvent` until it receives it. This port
 * has exactly one user, so the queue holds at most one event that is armed when
 * `sceUserServiceInitialize` runs and consumed by the first `GetEvent` call.
 *
 * The record is shadPS4's `OrbisUserServiceEvent` (userservice.h, GPL-2.0;
 * docs/REFERENCES.md): `{ OrbisUserServiceEventType event; OrbisUserServiceUserId
 * userId; }`, two s32, 8 bytes, with `Login = 0` and `Logout = 1`.
 *
 * Kept as inline functions in a header so the state machine can be tested without a
 * guest: tests/test_user_event.c drives it directly.
 */
#ifndef P2_RUNTIME_USER_EVENT_H
#define P2_RUNTIME_USER_EVENT_H

#include <stdint.h>

#define P2_USER_EVENT_LOGIN 0
#define P2_USER_EVENT_LOGOUT 1

typedef struct {
    int32_t event;
    int32_t user_id;
} p2_user_event;

typedef struct {
    int32_t pending; /* 1 when an event is queued */
    int32_t event;
    int32_t user_id;
} p2_user_event_queue;

static inline void p2_user_event_init(p2_user_event_queue *q)
{
    q->pending = 0;
    q->event = 0;
    q->user_id = 0;
}

/* Arms one event. A queue that already holds an event keeps it: the service raises
 * events one at a time and the guest consumes them one at a time. */
static inline void p2_user_event_arm(p2_user_event_queue *q, int32_t event, int32_t user_id)
{
    if (q->pending)
        return;
    q->pending = 1;
    q->event = event;
    q->user_id = user_id;
}

/* 1 and the event copied out when one was queued, 0 when the queue is empty. */
static inline int p2_user_event_pop(p2_user_event_queue *q, p2_user_event *out)
{
    if (!q->pending)
        return 0;
    out->event = q->event;
    out->user_id = q->user_id;
    q->pending = 0;
    return 1;
}

#endif /* P2_RUNTIME_USER_EVENT_H */
