/* The libScePad data surface, shared by the module and its layout test.
 *
 * Offsets are the public OrbisPadData / OrbisPadControllerInformation layout
 * (shadPS4 src/core/libraries/pad/pad.h, GPL-2.0; see docs/REFERENCES.md). The
 * test pins them so a struct change cannot silently move buttons into the stick
 * bytes. */
#ifndef P2_RUNTIME_LIBPAD_H
#define P2_RUNTIME_LIBPAD_H

#include <stdint.h>

/* OrbisPadButtonDataOffset (shadPS4 pad.h). */
#define P2_PAD_BTN_L3 0x2u
#define P2_PAD_BTN_R3 0x4u
#define P2_PAD_BTN_OPTIONS 0x8u
#define P2_PAD_BTN_UP 0x10u
#define P2_PAD_BTN_RIGHT 0x20u
#define P2_PAD_BTN_DOWN 0x40u
#define P2_PAD_BTN_LEFT 0x80u
#define P2_PAD_BTN_L2 0x100u
#define P2_PAD_BTN_R2 0x200u
#define P2_PAD_BTN_L1 0x400u
#define P2_PAD_BTN_R1 0x800u
#define P2_PAD_BTN_TRIANGLE 0x1000u
#define P2_PAD_BTN_CIRCLE 0x2000u
#define P2_PAD_BTN_CROSS 0x4000u
#define P2_PAD_BTN_SQUARE 0x8000u

#define P2_PAD_DATA_SIZE 0x80u
#define P2_PAD_OFF_BUTTONS 0x00u
#define P2_PAD_OFF_LSTICK 0x04u /* x, y */
#define P2_PAD_OFF_RSTICK 0x06u /* x, y */
#define P2_PAD_OFF_ANALOG 0x08u /* l2, r2 */
#define P2_PAD_OFF_ORIENTATION 0x10u /* 4 floats; at rest 0,0,0,1 */
#define P2_PAD_OFF_TOUCHNUM 0x38u
#define P2_PAD_OFF_CONNECTED 0x50u
#define P2_PAD_OFF_TIMESTAMP 0x58u
#define P2_PAD_OFF_CONNECTEDCOUNT 0x70u

#define P2_PAD_CTRLINFO_SIZE 0x1cu
#define P2_PAD_CTRL_OFF_PIXELDENSITY 0x00u
#define P2_PAD_CTRL_OFF_RESOLUTION 0x04u /* u16 x, u16 y */
#define P2_PAD_CTRL_OFF_DEADZONE 0x08u /* left, right */
#define P2_PAD_CTRL_OFF_CONN_TYPE 0x0au
#define P2_PAD_CTRL_OFF_CONN_COUNT 0x0bu
#define P2_PAD_CTRL_OFF_CONNECTED 0x0cu
#define P2_PAD_CTRL_OFF_DEVICE_CLASS 0x10u

/* Builds the guest's OrbisPadData view at `data` (P2_PAD_DATA_SIZE bytes) from
 * the module's current key state. `now_us` goes into the timestamp field.
 * Exposed for tests/test_pad.c, which drives the key table directly. */
void p2_pad_build_data(uint8_t *data, uint64_t now_us);

/* The current button mask from every input source (keyboard, gamepad, scripted
 * overlay), without consuming a guest read. The system dialog polls this so a
 * pad OK/close reaches a modal even when the guest stops polling the pad while
 * the dialog is up. */
uint32_t p2_pad_current_buttons(void);

/* Filters the guest-visible button mask while a modal system dialog runs (it owns
 * the pad) and until a button it consumed is released. */
uint32_t p2_pad_modal_filter_buttons(uint32_t raw, int modal_running);

/* Prints, once, from the runner's exit path: how many pad reads the guest made,
 * how often the button mask changed, the last mask, and which host device is
 * behind it. The read count is what separates a guest that polls the pad from
 * one that never asks. */
void p2_pad_summary(void);

/* The key slots the reader thread fills; tests set them to simulate keys. */
enum {
    P2_K_UP, P2_K_DOWN, P2_K_LEFT, P2_K_RIGHT,
    P2_K_W, P2_K_A, P2_K_S, P2_K_D,
    P2_K_I, P2_K_J, P2_K_K, P2_K_L,
    P2_K_CROSS, P2_K_OPTIONS, P2_K_SQUARE, P2_K_TRIANGLE,
    P2_K_L1, P2_K_R1, P2_K_L2, P2_K_R2,
    P2_K_L3, P2_K_R3,
    P2_K_COUNT
};

/* Sets one key slot as the reader thread would (1 pressed, 0 released). */
void p2_pad_test_set_key(int slot, int pressed);

/* Feeds the gamepad table as the SDL3 reader would: button bits, the four stick
 * axes in SDL3's -32768..32767, and the two triggers in 0..32767. Exposed so
 * tests/test_pad.c can check the whole SDL3 -> OrbisPadData path without a
 * physical controller. */
void p2_pad_test_set_gamepad(uint32_t buttons, int lx, int ly, int rx, int ry, int lt, int rt);

/* Converts one host absolute-axis sample to the DS4 byte the guest reads.
 * `min`/`max` are the axis range the host reported (EVIOCGABS), so a 0..255
 * controller and a -32768..32767 one both land on 128 at rest. A dead zone of
 * 1/16 of the travel around the centre reads as exactly 128, and the remaining
 * travel is rescaled so that the extremes still reach 0 and 255. An axis the
 * host does not really expose (max <= min) is centre, never a clamped extreme. */
uint8_t p2_pad_axis_to_byte(int raw, int min, int max);

/* Converts an SDL3 analogue trigger (0..32767, 0 = released) to the guest's
 * 0..255 analogue byte. Triggers have no centre, so unlike a stick this maps the
 * whole travel; anything outside the axis range clamps instead of wrapping. */
uint8_t p2_pad_trigger_to_byte(int value);

#endif /* P2_RUNTIME_LIBPAD_H */
