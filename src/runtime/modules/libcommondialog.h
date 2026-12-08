/* libSceCommonDialog state, shared with the dialog modules that require it.
 *
 * The save-data dialog refuses to initialize until the common dialog is up
 * (`sceSaveDataDialogInitialize` -> NOT_SYSTEM_INITIALIZED), so that module asks this
 * one instead of keeping a second copy of the flag. The test reset lives in
 * `tests/dialog_test_hooks.h` so the production surface stays the query alone.
 */
#ifndef P2_RUNTIME_MODULES_LIBCOMMONDIALOG_H
#define P2_RUNTIME_MODULES_LIBCOMMONDIALOG_H

int p2_commondialog_initialized(void);

#endif
