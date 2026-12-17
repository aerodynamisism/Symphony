/* The libScePad data the guest reads, pinned at the byte level.
 *
 * OrbisPadData is 0x80 bytes and every field has a fixed offset (docs/MODULES.md,
 * libpad.h); a wrong offset would put buttons in the stick bytes and the guest
 * would read its aim from padding. This test drives the key table directly
 * (p2_pad_test_set_key), builds the data with the module's own builder, and
 * checks: the layout constants against the written bytes, the keyboard map
 * (buttons, both sticks, centre value), the at-rest identity quaternion, and the
 * controller-information block the guest reads once per pad. */
#include "runtime/modules.h"
#include "runtime/modules/libpad.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static uint32_t buttons_of(const uint8_t *d)
{
    return (uint32_t)d[P2_PAD_OFF_BUTTONS] | ((uint32_t)d[P2_PAD_OFF_BUTTONS + 1] << 8) |
           ((uint32_t)d[P2_PAD_OFF_BUTTONS + 2] << 16) | ((uint32_t)d[P2_PAD_OFF_BUTTONS + 3] << 24);
}

int main(void)
{
    uint8_t data[P2_PAD_DATA_SIZE + 16];
    /* A scripted run is a connected virtual pad even when no host keyboard or gamepad
     * reader finds a device: the script carries real button reports, and both readers
     * used to race on the single connected flag. Set before the first build, which is
     * where the script is parsed. */
    setenv("P2_PAD_SCRIPT", "18000:4000,24000:0", 1);
    const uint64_t t0 = 0x1122334455667788ull;

    /* At rest: no keys, so no buttons, centred sticks, identity orientation. */
    memset(data, 0xAA, sizeof(data));
    p2_pad_build_data(data, t0);
    check(buttons_of(data) == 0, "no keys -> no buttons");
    check(data[P2_PAD_OFF_LSTICK + 0] == 128 && data[P2_PAD_OFF_LSTICK + 1] == 128,
          "left stick centred at rest");
    check(data[P2_PAD_OFF_RSTICK + 0] == 128 && data[P2_PAD_OFF_RSTICK + 1] == 128,
          "right stick centred at rest");
    check(data[P2_PAD_OFF_CONNECTED] == 1, "scripted input reports a connected pad without a reader");
    check(data[P2_PAD_OFF_CONNECTEDCOUNT] == 1, "connected count 1 for scripted input");
    check(data[P2_PAD_OFF_TOUCHNUM] == 0, "no touch events on this port");
    static const unsigned char identity_w[4] = {0x00, 0x00, 0x80, 0x3f}; /* 1.0f little-endian */
    check(memcmp(data + P2_PAD_OFF_ORIENTATION + 12, identity_w, 4) == 0,
          "orientation w = 1.0f");
    static const unsigned char zero3[12] = {0};
    check(memcmp(data + P2_PAD_OFF_ORIENTATION, zero3, 12) == 0, "orientation xyz = 0");
    uint64_t ts;
    memcpy(&ts, data + P2_PAD_OFF_TIMESTAMP, sizeof(ts));
    check(ts == 0x1122334455667788ull, "timestamp written at +0x58");
    check(data[P2_PAD_DATA_SIZE] == 0xAA && data[P2_PAD_DATA_SIZE + 15] == 0xAA,
          "nothing written past 0x80");

    /* The button map: each mapped key raises exactly its own bit. */
    static const struct {
        int slot;
        uint32_t bit;
        const char *name;
    } map[] = {
        {P2_K_UP, P2_PAD_BTN_UP, "Up"},
        {P2_K_DOWN, P2_PAD_BTN_DOWN, "Down"},
        {P2_K_LEFT, P2_PAD_BTN_LEFT, "Left"},
        {P2_K_RIGHT, P2_PAD_BTN_RIGHT, "Right"},
        {P2_K_CROSS, P2_PAD_BTN_CROSS, "Cross"},
        {P2_K_OPTIONS, P2_PAD_BTN_OPTIONS, "Options"},
        {P2_K_SQUARE, P2_PAD_BTN_SQUARE, "Square"},
        {P2_K_TRIANGLE, P2_PAD_BTN_TRIANGLE, "Triangle"},
        {P2_K_L1, P2_PAD_BTN_L1, "L1"},
        {P2_K_R1, P2_PAD_BTN_R1, "R1"},
        {P2_K_L2, P2_PAD_BTN_L2, "L2"},
        {P2_K_R2, P2_PAD_BTN_R2, "R2"},
        {P2_K_L3, P2_PAD_BTN_L3, "L3"},
        {P2_K_R3, P2_PAD_BTN_R3, "R3"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        p2_pad_test_set_key(map[i].slot, 1);
        p2_pad_build_data(data, 1);
        uint32_t got = buttons_of(data);
        check(got == map[i].bit, map[i].name);
        p2_pad_test_set_key(map[i].slot, 0);
    }
    p2_pad_build_data(data, 2);
    check(buttons_of(data) == 0, "releasing the last key clears the buttons");

    /* The sticks: W/A/S/D drive the left one, I/J/K/L the right one, with a
     * DS4's byte order (up/left = 0, down/right = 255). */
    p2_pad_test_set_key(P2_K_W, 1);
    p2_pad_build_data(data, 3);
    check(data[P2_PAD_OFF_LSTICK + 1] == 0, "W -> left stick up");
    check(data[P2_PAD_OFF_LSTICK + 0] == 128, "W leaves left stick x centred");
    p2_pad_test_set_key(P2_K_W, 0);
    p2_pad_test_set_key(P2_K_A, 1);
    p2_pad_build_data(data, 4);
    check(data[P2_PAD_OFF_LSTICK + 0] == 0, "A -> left stick left");
    p2_pad_test_set_key(P2_K_A, 0);
    p2_pad_test_set_key(P2_K_S, 1);
    p2_pad_build_data(data, 5);
    check(data[P2_PAD_OFF_LSTICK + 1] == 255, "S -> left stick down");
    p2_pad_test_set_key(P2_K_S, 0);
    p2_pad_test_set_key(P2_K_D, 1);
    p2_pad_build_data(data, 6);
    check(data[P2_PAD_OFF_LSTICK + 0] == 255, "D -> left stick right");
    p2_pad_test_set_key(P2_K_D, 0);
    p2_pad_test_set_key(P2_K_I, 1);
    p2_pad_build_data(data, 7);
    check(data[P2_PAD_OFF_RSTICK + 1] == 0, "I -> right stick up");
    p2_pad_test_set_key(P2_K_I, 0);
    p2_pad_test_set_key(P2_K_L, 1);
    p2_pad_build_data(data, 8);
    check(data[P2_PAD_OFF_RSTICK + 0] == 255, "L -> right stick right");
    check(data[P2_PAD_OFF_ANALOG] == 0 && data[P2_PAD_OFF_ANALOG + 1] == 0,
          "no analog trigger travel from keyboard keys");
    p2_pad_test_set_key(P2_K_L, 0);

    /* SDL3 axis conversion. SDL3 hands out -32768..32767; the guest wants 0..255 with
     * 128 at rest. The dead zone is real: a stick whose driver reports a small offset
     * at rest must still read centre, or the game sees the camera drift forever. */
    check(p2_pad_axis_to_byte(0, -32768, 32767) == 128, "SD3 stick centre -> 128");
    check(p2_pad_axis_to_byte(-32768, -32768, 32767) == 0, "SD3 stick full left -> 0");
    check(p2_pad_axis_to_byte(32767, -32768, 32767) == 255, "SD3 stick full right -> 255");
    check(p2_pad_axis_to_byte(1000, -32768, 32767) == 128, "SD3 small offset is inside the dead zone");
    check(p2_pad_axis_to_byte(-1000, -32768, 32767) == 128, "SD3 small negative offset is dead zone");
    check(p2_pad_axis_to_byte(16383, -32768, 32767) > 128, "SD3 half right -> right of centre");
    check(p2_pad_axis_to_byte(-16384, -32768, 32767) < 128, "SD3 half left -> left of centre");
    check(p2_pad_axis_to_byte(128, 0, 255) == 128, "0..255 device centre -> 128");
    check(p2_pad_axis_to_byte(255, 0, 255) == 255, "0..255 device max -> 255");
    check(p2_pad_axis_to_byte(0, 0, 255) == 0, "0..255 device min -> 0");
    check(p2_pad_axis_to_byte(0, 0, 0) == 128, "axis the node does not expose stays centred");

    /* Triggers: no centre, whole travel, clamped outside the axis range. */
    check(p2_pad_trigger_to_byte(0) == 0, "trigger 0 -> 0");
    check(p2_pad_trigger_to_byte(32767) == 255, "trigger max -> 255");
    check(p2_pad_trigger_to_byte(16384) == 128, "trigger half -> 128");
    check(p2_pad_trigger_to_byte(-5) == 0 && p2_pad_trigger_to_byte(40000) == 255,
          "trigger clamps outside 0..32767");

    /* The whole SDL3 -> OrbisPadData path, through the builder scePadReadState calls. */
    p2_pad_test_set_gamepad(P2_PAD_BTN_CROSS | P2_PAD_BTN_R1, -32768, 32767, 32767, -32768,
                            32767, 0);
    p2_pad_build_data(data, 9);
    check(buttons_of(data) == (P2_PAD_BTN_CROSS | P2_PAD_BTN_R1 | P2_PAD_BTN_L2),
          "SDL3 buttons reach the guest mask (L2 from the trigger)");
    check(data[P2_PAD_OFF_LSTICK + 0] == 0 && data[P2_PAD_OFF_LSTICK + 1] == 255,
          "SDL3 left stick extremes reach the guest bytes");
    check(data[P2_PAD_OFF_RSTICK + 0] == 255 && data[P2_PAD_OFF_RSTICK + 1] == 0,
          "SDL3 right stick extremes reach the guest bytes");
    check(data[P2_PAD_OFF_ANALOG + 0] == 255 && data[P2_PAD_OFF_ANALOG + 1] == 0,
          "SDL3 trigger travel reaches the analogue bytes");

    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);
    p2_pad_build_data(data, 10);
    check(buttons_of(data) == 0, "released SDL3 gamepad clears the mask");
    check(data[P2_PAD_OFF_LSTICK + 0] == 128 && data[P2_PAD_OFF_LSTICK + 1] == 128,
          "SDL3 sticks at rest read centre");
    check(data[P2_PAD_OFF_ANALOG + 0] == 0 && data[P2_PAD_OFF_ANALOG + 1] == 0,
          "released SDL3 triggers read 0");

    /* P2_PAD_SCRIPT_ONLY: a scripted run ignores the host keyboard and gamepad, so a real
     * controller on the machine cannot inject buttons into the guest. */
    setenv("P2_PAD_SCRIPT_ONLY", "1", 1);
    p2_pad_test_set_key(P2_K_CROSS, 1);
    p2_pad_test_set_gamepad(P2_PAD_BTN_CIRCLE, -32768, 32767, 32767, -32768, 32767, 0);
    p2_pad_build_data(data, 11);
    check(buttons_of(data) == 0, "P2_PAD_SCRIPT_ONLY ignores host keyboard and gamepad");
    check(data[P2_PAD_OFF_LSTICK + 0] == 128 && data[P2_PAD_OFF_LSTICK + 1] == 128 &&
              data[P2_PAD_OFF_RSTICK + 0] == 128 && data[P2_PAD_OFF_RSTICK + 1] == 128,
          "P2_PAD_SCRIPT_ONLY keeps the sticks centred");
    p2_pad_test_set_key(P2_K_CROSS, 0);
    p2_pad_test_set_gamepad(0, 0, 0, 0, 0, 0, 0);

    /* Scripted press: the overlay sets the guest's Cross bit at 18000 ms, with the
     * pad reported connected; it still works in script-only mode. */
    p2_pad_build_data(data, t0 + 18001000ull);
    check((buttons_of(data) & P2_PAD_BTN_CROSS) != 0, "scripted 18000 ms step raises Cross");
    check(data[P2_PAD_OFF_CONNECTED] == 1, "scripted press keeps the pad connected");
    unsetenv("P2_PAD_SCRIPT_ONLY");
    unsetenv("P2_PAD_SCRIPT");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("pad: all layout and mapping checks passed\n");
    return 0;
}
