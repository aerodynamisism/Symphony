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
 *   - `p2_switch_wait_reason(state, ctl_phase, gate)` is the screen switch's own state table
 *     (`0x403000a0`: `jmp *0x40300220[state]`): state 0 advances on the gate (`0x403000ce`), state 1
 *     advances only when the controller's `+0x1c` is 1 (`0x403000ed: cmpl $0x1,0x1c(%rdi)`), and the
 *     other states are not reached yet.
 *
 * Encoding the branches here keeps one copy of each rule, so the log line, the test and the reading
 * of the image cannot drift apart. Nothing writes guest memory.
 */

#include "runtime/modules.h"

int p2_pump_gate(unsigned b0)
{
    return (int)(b0 & 1u);
}

int p2_switch_wait_reason(unsigned state, int ctl_phase, int gate)
{
    if (state == 0u)
        return gate ? P2_SWITCH_WAIT_NONE : P2_SWITCH_WAIT_GATE;
    if (state == 1u)
        return ctl_phase == 1 ? P2_SWITCH_WAIT_NONE : P2_SWITCH_WAIT_CTL_PHASE;
    return P2_SWITCH_WAIT_NONE;
}
