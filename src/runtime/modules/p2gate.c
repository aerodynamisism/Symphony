/* Two branches the app's own front end selects on, as value functions.
 *
 * Both are decoded from the image (`out/disasm/load0.txt`), and both are used where the port has to
 * name why the app is waiting instead of guessing:
 *
 *   - `p2_pump_gate(b0)` is `Sexy::OrbisProfileData`'s vtable slot `0xc0` (`0x40849c40`):
 *         mov 0xb0(%rdi),%al ; and $1,%al ; ret
 *     The App update asks it at `0x40003109` and skips its whole message pump when the answer is 0
 *     (`0x40003111: je 0x40003253`), and the pump is where `0x40014030` runs.
 *
 *   - `p2_switch_wait_reason(state, ctl_phase, gate, screen_result, mode_phase)` is the screen
 *     switch's own state table (`0x403000a0`: `jmp *0x40300220[state]`, eight entries decoded from the
 *     table): state 0 advances on the gate (`0x403000ce`), state 1 only when the controller's `+0x1c`
 *     is 1 (`0x403000ed`), state 2 advances on any of the current screen's `+0x48` results 1, 2, 3, 6
 *     or 7 (`0x40300108`, which maps 7 -> 1, 2 -> 3, 3 -> 4, 1 -> 5, 6 -> 6; 0, 4, 5, 8 and other
 *     values fall through with no state change), and state 3 only when the single-player mode
 *     state's `+0x118` is `0x12` (`0x4030013e`). States 4 to 7 wait on fields this port does not
 *     model yet and are reported as no wait rather than guessed.
 *
 *   - `p2_store_src_index()` decodes which register a store instruction's value comes from (or says the
 *     value is an immediate), so the write watch can print the value a guest store is about to write
 *     without single-stepping the instruction. Encodings: `REX 89 /r` and `REX C7 /0 imm32`.
 *
 *   - `p2_chain_target(value, off)` is the address a chained write watch follows a stored pointer to
 *     (`src/boot/boot.c`): the value a pointer field receives plus the field's own offset. It is 0 when
 *     the store wrote a null pointer, which must not arm a watch at `0 + off`.
 *
 *   - `p2_scene_present(record)` is the App update's own test at `0x400030c0`: `test %r14,%r14;
 *     je 0x40003253`, where r14 is the value the profile driver's slot 0x70 (`0x403afda0`, itself
 *     `mov 0x38(%rdi),%rax`) returned. A zero here skips the message pump `0x40014030` where input
 *     reaches the screen controller.
 *
 * Encoding the branches here keeps one copy of each rule, so the log line, the test and the reading
 * of the image cannot drift apart. Nothing writes guest memory.
 */

#include "runtime/modules.h"

int p2_pump_gate(unsigned b0)
{
    return (int)(b0 & 1u);
}

int p2_store_src_index(const unsigned char *b, int *imm_out)
{
    if (!b)
        return -1;
    int i = 0;
    while (i < 3 && (b[i] == 0x66 || b[i] == 0x67 || b[i] == 0xf3 || b[i] == 0xf2))
        i++;
    int rex = -1;
    if (b[i] >= 0x40 && b[i] <= 0x4f)
        rex = b[i++];
    const unsigned char op = b[i++];
    if (imm_out)
        *imm_out = 0;
    if (op == 0xc7) {
        if (imm_out)
            *imm_out = 1;
        return -1; /* immediate form: the value is in the instruction, not a register */
    }
    if (op != 0x89)
        return -1; /* not a store: a compare (0x39) or anything else is not the watch's business */
    const unsigned char m = b[i];
    if ((m >> 6) == 3)
        return -1; /* register to register: not a store */
    return (int)(((m >> 3) & 7) + ((rex > 0 && (rex & 0x4)) ? 8 : 0));
}

int p2_hw_is_guest(uint64_t addr)
{
    /* The image is mapped at 0x40000000..0x41545000 (guest addresses are the host addresses), so a
     * sample inside that range is guest code. Measured samples: 0x403b0203 (the setter's next
     * instruction) and the driver object itself at a host address in the 0x55... range. */
    return addr >= 0x40000000ull && addr < 0x41545000ull;
}

uint64_t p2_hw_store_site(uint64_t sample_ip, unsigned insn_len)
{
    /* A hardware write breakpoint reports the instruction pointer *after* the store it trapped, so the
     * store's own address is the sample minus the store's length. The driver's field is written by a
     * 4-byte `mov %rsi,0x38(%rbx)` at 0x403b01ff (`48 89 73 38`), which a sample at 0x403b0203 names. */
    if (!sample_ip || insn_len == 0 || insn_len > sample_ip)
        return 0;
    return sample_ip - insn_len;
}

int p2_store_disp8(const unsigned char *b)
{
    if (!b)
        return -1;
    int i = 0;
    while (i < 3 && (b[i] == 0x66 || b[i] == 0x67 || b[i] == 0xf3 || b[i] == 0xf2))
        i++;
    if (b[i] >= 0x40 && b[i] <= 0x4f)
        i++;
    const unsigned char op = b[i++];
    if (op != 0x89 && op != 0xc7)
        return -1;
    const unsigned char m = b[i];
    if ((m >> 6) != 1)
        return -1; /* not a disp8 form: the field offset is not in one byte */
    return (int)b[i + 1];
}

uint64_t p2_chain_target(uint64_t value, int off)
{
    if (!value)
        return 0;
    return value + (uint64_t)(uint32_t)off;
}

int p2_scene_present(uint64_t record)
{
    return record != 0 ? 1 : 0;
}

int p2_switch_wait_reason(unsigned state, int ctl_phase, int gate, int screen_result,
                          int mode_phase)
{
    if (state == 0u)
        return gate ? P2_SWITCH_WAIT_NONE : P2_SWITCH_WAIT_GATE;
    if (state == 1u)
        return ctl_phase == 1 ? P2_SWITCH_WAIT_NONE : P2_SWITCH_WAIT_CTL_PHASE;
    /* 0x40300108 (table entry 2 of 0x40300220): `mov 0x90(%rbx),%rax; mov 0x48(%rax),%ecx` jumps
     * through `0x4030014x` on the current screen's own result code: 7 -> switch state 1, 2 -> 3
     * (and clears `[b0+0x19]`), 3 -> 4, 1 -> 5, 6 -> 6. Measured 2026-12-15 (pa): a Cross press that
     * sets screen+0x48 to 1 moves the switch from state 2 to state 5, which the earlier {2,7} model
     * reported as a wait. A result of 0 (the initial menu state), 4, 5, 8 or unreadable falls through
     * with no state change. */
    if (state == 2u)
        return (screen_result == 1 || screen_result == 2 || screen_result == 3 ||
                screen_result == 6 || screen_result == 7)
                   ? P2_SWITCH_WAIT_NONE
                   : P2_SWITCH_WAIT_SCREEN_RESULT;
    /* 0x4030013e (table entry 3): `mov 0xb0(%rbx),%rcx; cmpl $0x12,0x118(%rcx)` - the single-player
     * mode state's own phase, and only 0x12 advances. */
    if (state == 3u)
        return mode_phase == 0x12 ? P2_SWITCH_WAIT_NONE : P2_SWITCH_WAIT_MODE_PHASE;
    return P2_SWITCH_WAIT_NONE;
}
