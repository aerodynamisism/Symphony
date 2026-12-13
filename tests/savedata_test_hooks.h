/* Test-only hooks for the save-data module.
 *
 * `libSceSaveData` is a process singleton, as the API is, and
 * `tests/test_savedata.c` walks more than one lifecycle in one process. The reset is
 * defined in the module but declared here, not in `src/`, so production code has no way
 * to call it by accident. The store root is overridden the same way: the test points the
 * search at a temporary directory it creates, so the test never depends on - and never
 * writes - the user's own save folder.
 */
#ifndef P2_TESTS_SAVEDATA_TEST_HOOKS_H
#define P2_TESTS_SAVEDATA_TEST_HOOKS_H

#include <stdint.h>

void p2_savedata_reset(void);
int p2_savedata_initialized(void);
const char *p2_savedata_store_root(void);
void p2_savedata_set_store_root(const char *root);

/* The store search without guest memory: fills `out` (each entry 32 bytes) and returns
 * the number of hits. */
unsigned p2_savedata_search(int user, const char *title_id, const char *pattern,
                            unsigned order, char *out, unsigned cap);

#endif
