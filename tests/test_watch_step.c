/* The range write watch's single-step state is per thread.
 *
 * A repeat watch lets a store outside its span through with a one-instruction TF window, then
 * re-protects the page on that thread's SIGTRAP. With one shared slot, a second thread faulting on
 * the same watched page overwrote or cleared the first thread's slot; the first trap then fell
 * through as a fatal signal (exit 133, 2026-12-16 (pq): host pthread_mutex_lock on the page the
 * default app-lifecycle watch protects). These checks fail with a single shared slot.
 */
#include "boot_watch_test_hooks.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "watch_step: FAILED: %s (line %d)\n", what, __LINE__);                 \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
    int main_taken;
    int take_ok;
    int got_i;
    uintptr_t got_page;
    int second_ok;
} peer_state;

static void *peer_thread(void *arg)
{
    peer_state *p = arg;
    p2_range_page_step_set(2, (uintptr_t)0x2000);
    pthread_mutex_lock(&p->mu);
    p->ready = 1;
    pthread_cond_broadcast(&p->cv);
    while (!p->main_taken)
        pthread_cond_wait(&p->cv, &p->mu);
    pthread_mutex_unlock(&p->mu);
    p->take_ok = p2_range_page_step_take(&p->got_i, &p->got_page);
    p->second_ok = p2_range_page_step_take(NULL, NULL);
    return NULL;
}

int main(void)
{
    CHECK(p2_range_page_step_take(NULL, NULL) == 0, "a thread with no step has nothing to take");
    p2_range_page_step_set(1, (uintptr_t)0x1000);

    peer_state p;
    pthread_mutex_init(&p.mu, NULL);
    pthread_cond_init(&p.cv, NULL);
    p.ready = 0;
    p.main_taken = 0;
    p.take_ok = 0;
    p.got_i = -1;
    p.got_page = 0;
    p.second_ok = -1;

    pthread_t th;
    if (pthread_create(&th, NULL, peer_thread, &p) != 0) {
        fprintf(stderr, "watch_step: FAILED: could not start the peer thread\n");
        return 1;
    }
    pthread_mutex_lock(&p.mu);
    while (!p.ready)
        pthread_cond_wait(&p.cv, &p.mu);
    int i = -1;
    uintptr_t page = 0;
    const int ok = p2_range_page_step_take(&i, &page);
    p.main_taken = 1;
    pthread_cond_broadcast(&p.cv);
    pthread_mutex_unlock(&p.mu);
    pthread_join(th, NULL);

    CHECK(ok == 1, "the main thread takes its own pending step");
    CHECK(i == 1 && page == (uintptr_t)0x1000,
          "the peer thread's set did not replace the main thread's step");
    CHECK(p2_range_page_step_take(NULL, NULL) == 0, "a taken step is cleared");
    CHECK(p.take_ok == 1, "the peer thread takes its own pending step");
    CHECK(p.got_i == 2 && p.got_page == (uintptr_t)0x2000,
          "the peer thread's step survived the main thread's take");
    CHECK(p.second_ok == 0, "the peer thread's taken step is cleared");

    pthread_cond_destroy(&p.cv);
    pthread_mutex_destroy(&p.mu);
    return g_failures ? 1 : (printf("watch_step: ok\n"), 0);
}
