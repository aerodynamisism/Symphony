/* The import trampoline.
 *
 * A PS4 import stub ends in `jmp`, so when the guest calls one the return
 * address on the stack is the guest's own and the argument registers are exactly
 * what the exported function would receive. The trampoline has to hand all of
 * that to a C function without losing a register, and it has to sit within
 * rel32 reach of the stubs, which is why it is generated into a page next to the
 * image instead of being a normal function in the executable.
 *
 * The C side receives (index, a1..a6, return_address): the index the stub left
 * in eax, the guest's six integer arguments in order, and the guest return
 * address, which the fault report and the import trace need.
 *
 * The return address is passed as the eighth argument, which lives in the
 * caller's outgoing argument area. The handler reads it where the compiler put it
 * and writes nothing there: a 2026-12-06 run that resumed at the guest TCB
 * 0x20800000 was traced with a watchpoint to the handler's own thread-local store
 * landing in guest memory while FS still held the guest TCB, not to a reuse of
 * this area (the FS order was the bug, fixed in boot.c). The ABI does let a callee
 * modify its incoming stack arguments, so a future change that wants the slot back
 * after a call has to keep its own copy rather than assume it.
 *
 * The continuation therefore comes back in a register the ABI returns anyway.
 * The handler returns `p2_dispatch_result` — `result` in rax (the guest's return
 * value) and `next` in rdx (the continuation) — and the trampoline jumps to rdx.
 * A single shared global is not usable here: two guest threads serve imports at
 * the same time, so one handler's store replaced the other's continuation and
 * that thread resumed at the wrong guest address holding another call's
 * registers (2026-12-05). Neither rax nor rdx is callee-saved for the guest, so
 * nothing the guest keeps across an import is disturbed.
 */
#ifndef P2_BOOT_DISPATCH_H
#define P2_BOOT_DISPATCH_H

#include <stdint.h>

/* Bytes p2_dispatch_emit() writes; the page layout reserves a power of two. */
#define P2_DISPATCH_SIZE 96u

/* What a patched stub's target returns: the guest result and where the
 * trampoline continues in the guest. SysV returns the two words in rax:rdx. */
typedef struct {
    uint64_t result;
    uint64_t next;
} p2_dispatch_result;

/* Writes the trampoline into `dst` (P2_DISPATCH_SIZE writable, executable bytes)
 * calling `target`, which must return `p2_dispatch_result`. x86-64 SysV only:
 * the argument shuffle is defined by that ABI. */
void p2_dispatch_emit(uint8_t *dst, uint64_t target);

#endif /* P2_BOOT_DISPATCH_H */
