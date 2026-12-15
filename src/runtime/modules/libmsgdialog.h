/* libSceMsgDialog state, shared with the presenter that draws its system overlay. */
#ifndef P2_RUNTIME_MODULES_LIBMSBDIALOG_H
#define P2_RUNTIME_MODULES_LIBMSBDIALOG_H

#include <stddef.h>
#include <stdint.h>

/* Draws the running dialog over an RGBA frame (R,G,B,A order, 4 bytes/pixel) and
 * returns 1 when anything was drawn, 0 when no dialog is open. */
int p2_msgdialog_draw_rgba(uint8_t *pixels, uint32_t width, uint32_t height, uint32_t pitch);

/* Copies the current dialog's text into out (NUL-terminated) and returns 1 when a
 * dialog is running, 0 otherwise. */
int p2_msgdialog_overlay_text(char *out, size_t size);

/* 1 while a modal dialog is running on screen (the system layer owns pad input). */
int p2_msgdialog_is_running(void);

#endif
