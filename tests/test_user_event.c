/* The libSceUserService event queue: one `Login` event for the one user, consumed
 * once, then the API's own "queue empty" answer.
 *
 * The record layout is the part that has to hold: the guest receives
 * `{ OrbisUserServiceEventType event; OrbisUserServiceUserId userId; }`, two s32 in 8
 * bytes, and a Login is 0 with a userId of 1. The guest's polling loop at guest
 * 0x39eb69 is what makes this the difference between a black screen and the title
 * screen, so each of these assertions is a fact the engine depends on.
 */
#include <stdio.h>
#include <string.h>

#include "runtime/user_event.h"

/* Not assert(): the build defines NDEBUG, which would compile every one of these
 * checks away and leave the variables unused. A failing check must fail the test. */
#define CHECK(c)                                                                      \
    do {                                                                              \
        if (!(c)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);              \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static int test_one_login_event_then_empty(void)
{
    p2_user_event_queue q;
    p2_user_event ev;

    p2_user_event_init(&q);
    CHECK(p2_user_event_pop(&q, &ev) == 0); /* nothing armed yet */

    p2_user_event_arm(&q, P2_USER_EVENT_LOGIN, 1);
    CHECK(p2_user_event_pop(&q, &ev) == 1);
    CHECK(ev.event == 0); /* OrbisUserServiceEventType::Login */
    CHECK(ev.user_id == 1);

    /* The queue holds one event at a time: the second poll is empty, which is what
     * makes the guest's loop terminate exactly once. */
    CHECK(p2_user_event_pop(&q, &ev) == 0);
    return 0;
}

static int test_arm_does_not_overwrite(void)
{
    p2_user_event_queue q;
    p2_user_event ev;

    p2_user_event_init(&q);
    p2_user_event_arm(&q, P2_USER_EVENT_LOGIN, 1);
    p2_user_event_arm(&q, P2_USER_EVENT_LOGOUT, 2); /* dropped: one already queued */
    CHECK(p2_user_event_pop(&q, &ev) == 1);
    CHECK(ev.event == P2_USER_EVENT_LOGIN);
    CHECK(ev.user_id == 1);
    return 0;
}

static int test_logout_is_a_distinct_event(void)
{
    p2_user_event_queue q;
    p2_user_event ev;

    p2_user_event_init(&q);
    p2_user_event_arm(&q, P2_USER_EVENT_LOGOUT, 3);
    CHECK(p2_user_event_pop(&q, &ev) == 1);
    CHECK(ev.event == 1); /* OrbisUserServiceEventType::Logout */
    CHECK(ev.user_id == 3);
    return 0;
}

static int test_record_is_eight_bytes_two_s32(void)
{
    p2_user_event ev;
    ev.event = P2_USER_EVENT_LOGIN;
    ev.user_id = 1;
    CHECK(sizeof(ev) == 8);

    unsigned char bytes[8];
    memcpy(bytes, &ev, sizeof(bytes));
    int32_t first, second;
    memcpy(&first, bytes, 4);
    memcpy(&second, bytes + 4, 4);
    CHECK(first == 0); /* event word at +0 */
    CHECK(second == 1); /* userId at +4 */
    return 0;
}

int main(void)
{
    if (test_one_login_event_then_empty() || test_arm_does_not_overwrite() ||
        test_logout_is_a_distinct_event() || test_record_is_eight_bytes_two_s32())
        return 1;
    printf("user_event: 4 test(s) passed\n");
    return 0;
    return 0;
}
