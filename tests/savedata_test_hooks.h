/* Test-only hooks for the save-data module.
 *
 * `libSceSaveData` is a process singleton, as the API is, and
 * `tests/test_savedata.c` walks more than one lifecycle in one process. The reset is
 * defined in the module but declared here, not in `src/`, so production code has no way
 * to call it by accident.
 */
#ifndef P2_TESTS_SAVEDATA_TEST_HOOKS_H
#define P2_TESTS_SAVEDATA_TEST_HOOKS_H

void p2_savedata_reset(void);
int p2_savedata_initialized(void);

#endif
