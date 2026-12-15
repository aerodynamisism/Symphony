/* Test-only hooks for the dialog modules.
 *
 * Both dialog libraries are process singletons, as the API is, and
 * `tests/test_savedatadialog.c` walks more than one lifecycle in one process. The
 * resets are defined in the modules but declared here, not in `src/`, so production code
 * has no way to call them by accident.
 */
#ifndef P2_TESTS_DIALOG_TEST_HOOKS_H
#define P2_TESTS_DIALOG_TEST_HOOKS_H

void p2_commondialog_reset(void);
void p2_savedatadialog_reset(void);
void p2_msgdialog_reset(void);
void p2_msgdialog_advance_ms(unsigned ms);
void p2_npwebapi_reset(void);
void p2_npcommerce_reset(void);
void p2_npcommerce_advance_ms(unsigned ms);

#endif
