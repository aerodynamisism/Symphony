/* Test-only hooks for the GNM driver module.
 *
 * `p2_gnm_resolve_for_test` is the address resolver the submit path uses
 * (gnm_gpu_resolve in src/runtime/modules/libgnmdriver.c). It is declared here,
 * not in src/, so production code has no way to call it by accident.
 */
#ifndef P2_TESTS_GNM_TEST_HOOKS_H
#define P2_TESTS_GNM_TEST_HOOKS_H

#include <stddef.h>
#include <stdint.h>

const uint8_t *p2_gnm_resolve_for_test(uint64_t gpu_addr, size_t len);

#endif /* P2_TESTS_GNM_TEST_HOOKS_H */
