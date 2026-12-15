/* The App's message-pump gate and the screen switch's state table, from the image.
 *
 * Both functions in `src/runtime/modules/p2gate.c` encode a branch read out of the guest image, so this
 * test holds them to that disassembly:
 *
 *   0x40849c40  mov 0xb0(%rdi),%al        (Sexy::OrbisProfileData vtable slot 0xc0)
 *   0x40849c46  and $0x1,%al
 *   0x40849c48  ret
 *   0x40003109  call *0xc0(%rax)          (App update asks the scene's profile object)
 *   0x40003111  je 0x40003253             (answer 0 skips the pump at 0x4000324e)
 *
 *   0x403000a0  mov 0x220(%rdi),%r15d     (the switch's state)
 *   0x403000b4  cmp $0x7,%r15
 *   0x403000c5  movslq (%rax,%r15,4),%rcx (table 0x40300220)
 *   0x403000e6  state 1: mov 0x88(%rbx),%rdi
 *   0x403000ed  cmpl $0x1,0x1c(%rdi)      (advance only when the controller's phase is 1)
 *   0x40300117  state 2: cmp $0x7,0x48(%rax)   (7 -> 1, 2 -> 3, 3 -> 4, 1 -> 5, 6 -> 6)
 *   0x40300145  state 3: cmpl $0x12,0x118(%rcx)
 *
 *   0x403b01ff  mov %rsi,0x38(%rbx)       (the app's setter: 48 89 73 38, value in RSI)
 *   0x403afda0  mov 0x38(%rdi),%rax       (the profile driver's active record; the chained watch
 *                                          follows a stored driver pointer to pointer+0x38)
 *   0x400030c0  test %r14,%r14 ; je 0x40003253
 */

#include "runtime/modules.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "pump_gate: FAILED: %s (line %d)\n", what, __LINE__);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

int main(void)
{
    /* Bit 0 only, and the byte is unsigned: the guest code masks, it does not test a signed char. */
    CHECK(p2_pump_gate(0x00) == 0, "0xb0 = 0 keeps the pump off");
    CHECK(p2_pump_gate(0x01) == 1, "0xb0 = 1 opens it");
    CHECK(p2_pump_gate(0xFF) == 1, "0xff still answers 1");
    CHECK(p2_pump_gate(0xFE) == 0, "other bits do not count");
    CHECK(p2_pump_gate(0x02) == 0, "bit 1 alone does not open it");

    /* The store-time hook reads the value from the register the instruction names, so the watch can
     * report what a guest store is about to write without single-stepping it. The bytes are the real
     * encodings of the two forms the image uses for the driver's field: `48 89 73 38` is
     * `mov %rsi,0x38(%rbx)` (the app's setter at 0x403b01ff) and `48 c7 43 38 00 00 00 00` is
     * `movq $0x0,0x38(%rbx)`, the clearing form. */
    {
        static const unsigned char setter[4] = {0x48, 0x89, 0x73, 0x38};
        static const unsigned char clear[8] = {0x48, 0xc7, 0x43, 0x38, 0x00, 0x00, 0x00, 0x00};
        static const unsigned char mov_r8[4] = {0x4c, 0x89, 0x43, 0x38}; /* mov %r8,0x38(%rbx) */
        int imm = -1;
        CHECK(p2_store_src_index(setter, &imm) == 6 && imm == 0, "48 89 73 38 reads RSI");
        CHECK(p2_store_src_index(clear, &imm) == -1 && imm == 1, "48 c7 43 38 is an immediate");
        CHECK(p2_store_src_index(mov_r8, &imm) == 8 && imm == 0, "REX.R names r8");
        /* The field offset both forms name, from the image: +0x38 of the store's base object. */
        CHECK(p2_store_disp8(setter) == 0x38, "48 89 73 38 stores to +0x38");
        CHECK(p2_store_disp8(clear) == 0x38, "48 c7 43 38 stores to +0x38");
        static const unsigned char nodisp[3] = {0x48, 0x89, 0x03}; /* mov %rax,(%rbx) */
        CHECK(p2_store_disp8(nodisp) == -1, "no displacement form reports -1");
        /* A hardware write breakpoint reports the pointer *after* the store: the image's 4-byte
         * `mov %rsi,0x38(%rbx)` at 0x403b01ff samples at 0x403b0203, the next instruction there. */
        CHECK(p2_hw_store_site(0x403b0203ull, 4u) == 0x403b01ffull, "sample 0x403b0203 is the store at 0x403b01ff");
        CHECK(p2_hw_store_site(0x403b0203ull, 0u) == 0, "no length, no site");
        /* Measured samples: the setter's next instruction is guest code, the driver object is the port's
         * heap. The setter's early-return compare at 0x403b01f9 (`cmp %rsi,0x38(%rbx)`, 48 39 73 38) is
         * not a store, so the decoder must not treat it as one. */
        CHECK(p2_hw_is_guest(0x403b0203ull) == 1, "0x403b0203 is in the image");
        CHECK(p2_hw_is_guest(0x55d195f00790ull) == 0, "a heap pointer is not in the image");
        static const unsigned char cmp38[4] = {0x48, 0x39, 0x73, 0x38};
        int immc = -1;
        CHECK(p2_store_src_index(cmp38, &immc) == -1 && immc == 0, "48 39 73 38 is a compare, not a store");
        /* The front-end notification the setter tail-calls into, read from the guest's own memory at run
         * time: [[[0x40d1d5a8]+0x900]+0x8]->slot 8 = 0x4017a230. The image's first three bytes there are
         * `48 8b 7f 10` (`mov 0x10(%rdi),%rdi`), i.e. a thunk, not a store. */
        CHECK(p2_hw_is_guest(0x4017a230ull) == 1, "the notification entry 0x4017a230 is guest code");
        static const unsigned char thunk[4] = {0x48, 0x8b, 0x7f, 0x10};
        int imt = -1;
        CHECK(p2_store_src_index(thunk, &imt) == -1 && imt == 0, "48 8b 7f 10 is a load, not a store");
    }

    /* The chained write watch follows a stored pointer to the field it names: the measured offset is
     * `+0x38` (the profile driver's active record, `0x403afda0: mov 0x38(%rdi),%rax`). A null store must
     * not arm a watch at `0 + 0x38`, and the sum must be the plain pointer plus the offset. */
    CHECK(p2_chain_target(0, 0x38) == 0, "a null store has no target");
    CHECK(p2_chain_target(0x55febc884f30ull, 0x38) == 0x55febc884f68ull, "pointer + 0x38");
    CHECK(p2_chain_target(0x55febc884f30ull, 0) == 0x55febc884f30ull, "offset 0 is the pointer");
    CHECK(p2_chain_target(1, 0x38) == 0x39, "no alignment is invented");

    /* The App update's own scene test (`0x400030c0 test %r14,%r14` / `je 0x40003253`): the driver's
     * getter `0x403afda0` returns the field verbatim, so only a zero skips the pump. */
    CHECK(p2_scene_present(0) == 0, "no record skips the pump");
    CHECK(p2_scene_present(1) == 1, "any non-zero pointer reaches the pump");
    CHECK(p2_scene_present(0x5566276d1f30ull) == 1, "a guest heap pointer reaches the pump");

    /* State 0 advances on the app's gate (`0x403000ce`), and only then. */
    CHECK(p2_switch_wait_reason(0, 0, 0, 0, 0) == P2_SWITCH_WAIT_GATE, "state 0 waits for the gate");
    CHECK(p2_switch_wait_reason(0, 0, 1, 0, 0) == P2_SWITCH_WAIT_NONE, "state 0 advances on the gate");
    CHECK(p2_switch_wait_reason(0, 1, 1, 0, 0) == P2_SWITCH_WAIT_NONE, "state 0 ignores the phase");

    /* State 1 needs the controller's own phase to be 1 (`0x403000ed`), whatever the phase was before. */
    CHECK(p2_switch_wait_reason(1, 0, 1, 0, 0) == P2_SWITCH_WAIT_CTL_PHASE,
          "state 1 waits while the phase is 0");
    CHECK(p2_switch_wait_reason(1, 1, 1, 0, 0) == P2_SWITCH_WAIT_NONE, "phase 1 releases state 1");
    CHECK(p2_switch_wait_reason(1, 2, 1, 0, 0) == P2_SWITCH_WAIT_CTL_PHASE,
          "phase 2 is not the value 0x403000ed compares against");
    CHECK(p2_switch_wait_reason(1, -1, 1, 0, 0) == P2_SWITCH_WAIT_CTL_PHASE,
          "an unreadable phase is not phase 1");

    /* State 2 (`0x40300108`) advances on the current screen's own `+0x48` results 1, 2, 3, 6 and 7:
     * each jump target maps the result to a next switch state (7 -> 1, 2 -> 3, 3 -> 4, 1 -> 5,
     * 6 -> 6). The measured run (pa) moved the switch from state 2 to state 5 on result 1. */
    CHECK(p2_switch_wait_reason(2, 1, 1, 0, 0) == P2_SWITCH_WAIT_SCREEN_RESULT,
          "state 2 waits while the screen holds 0");
    CHECK(p2_switch_wait_reason(2, 1, 1, 2, 0) == P2_SWITCH_WAIT_NONE, "screen 2 advances state 2");
    CHECK(p2_switch_wait_reason(2, 1, 1, 7, 0) == P2_SWITCH_WAIT_NONE, "screen 7 advances state 2");
    CHECK(p2_switch_wait_reason(2, 1, 1, 3, 0) == P2_SWITCH_WAIT_NONE, "screen 3 advances state 2");
    CHECK(p2_switch_wait_reason(2, 1, 1, 1, 0) == P2_SWITCH_WAIT_NONE, "screen 1 advances state 2");
    CHECK(p2_switch_wait_reason(2, 1, 1, 6, 0) == P2_SWITCH_WAIT_NONE, "screen 6 advances state 2");
    CHECK(p2_switch_wait_reason(2, 1, 1, 4, 0) == P2_SWITCH_WAIT_SCREEN_RESULT,
          "screen 4 is not a jump-table case");
    CHECK(p2_switch_wait_reason(2, 1, 1, 5, 0) == P2_SWITCH_WAIT_SCREEN_RESULT,
          "screen 5 is not a jump-table case");
    CHECK(p2_switch_wait_reason(2, 1, 1, -1, 0) == P2_SWITCH_WAIT_SCREEN_RESULT,
          "an unreadable screen code is not a release");

    /* State 3 (`0x4030013e`) advances at `[switch+0xb0]+0x118 == 0x12` and at nothing else. */
    CHECK(p2_switch_wait_reason(3, 1, 1, 0, 0) == P2_SWITCH_WAIT_MODE_PHASE,
          "state 3 waits while the mode phase is 0");
    CHECK(p2_switch_wait_reason(3, 1, 1, 0, 0x12) == P2_SWITCH_WAIT_NONE,
          "mode phase 0x12 releases state 3");
    CHECK(p2_switch_wait_reason(3, 1, 1, 0, 0x13) == P2_SWITCH_WAIT_MODE_PHASE,
          "another mode phase does not release it");

    /* States 4 to 7 wait on fields this port does not model yet: they are not reported as the chain
     * above, and nothing is invented for them. */
    CHECK(p2_switch_wait_reason(4, 0, 0, 0, 0) == P2_SWITCH_WAIT_NONE, "state 4 is a later chain");
    CHECK(p2_switch_wait_reason(7, 0, 0, 0, 0) == P2_SWITCH_WAIT_NONE, "state 7 is a later chain");
    return g_failures ? 1 : (printf("pump_gate: ok\n"), 0);
}
