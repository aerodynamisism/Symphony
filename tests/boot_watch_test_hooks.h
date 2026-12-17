/* Test hooks for the range write watch's per-thread single-step state (src/boot/boot.c).
 *
 * The handler uses these accessors to remember which watched range page a thread is stepping
 * over; `tests/test_watch_step.c` drives two threads through them to pin that one thread's fault
 * cannot overwrite or clear another thread's step.
 */
#ifndef P2_TESTS_BOOT_WATCH_TEST_HOOKS_H
#define P2_TESTS_BOOT_WATCH_TEST_HOOKS_H

#include <stdint.h>

void p2_range_page_step_set(int i, uintptr_t page);
int p2_range_page_step_take(int *i, uintptr_t *page);

#endif /* P2_TESTS_BOOT_WATCH_TEST_HOOKS_H */
