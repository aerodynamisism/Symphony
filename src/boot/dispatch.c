/* Emits the import trampoline. See dispatch.h for the contract.
 *
 * Entry state (the guest called a stub, which jumped here):
 *   eax = import index, rsp 16-byte aligned minus 8, [rsp] = guest return
 *   address, rdi/rsi/rdx/rcx/r8/r9 = the guest's six integer arguments.
 *
 * The trampoline reshuffles those into the C call
 *   target(index, a1, a2, a3, a4, a5, a6, guest_rsp, return_address)
 * so nothing is lost. guest_rsp is the guest's rsp at the import site, which is
 * where its *stack* arguments live: a PS4 export can take more than six (a
 * seven-argument call such as sceGnmSubmitAndFlipCommandBuffers carries
 * bufferIndex, flipMode and flipArg there), and an export can only read them if it
 * knows where the guest stack was. It is passed per call, never kept in a global:
 * two guest threads serve imports at the same time.
 *
 *   movslq %eax,%rax        index, sign extended
 *   sub    $8,%rsp          keep rsp 16-byte aligned for the call
 *   mov    %r9,(%rsp)       a6 in the first stack argument slot
 *   mov    %r8,%r9          a5
 *   mov    %rcx,%r8         a4
 *   mov    %rdx,%rcx        a3
 *   mov    %rsi,%rdx        a2
 *   mov    %rdi,%rsi        a1
 *   mov    %rax,%rdi        index
 *   movabs $target,%r11 ; call *%r11
 *   mov    %rdx,%r10        continuation the handler returns in rdx
 *   add    $0x30,%rsp       drop the three slots and the guest's return slot
 *   jmp    *%r10
 *
 * The continuation cannot come from the eighth (stack) argument slot: it also
 * sits at [rsp+16] for the callee, and a callee may reuse its incoming argument
 * area for locals, which this handler does. It cannot come from a global slot
 * either: two guest threads serve imports at the same time, so one handler's
 * store overwrote the other's continuation and that thread resumed at the wrong
 * guest address with the wrong registers (2026-12-05: the BankManager worker
 * resumed at 0x69565b holding another call's r12/rbx, and the main thread at
 * 0x8bb397 with r13 = 0). The handler therefore returns both values in registers
 * the ABI returns anyway: the guest result in rax and the continuation in rdx.
 * Neither is a guest callee-saved register, so nothing the guest keeps across an
 * import is disturbed: only r10 and r11 are touched.
 *
 * Floating-point results do not travel through this frame: the handler writes
 * xmm0/xmm1 directly (a register move, no memory), which is also where the SysV
 * ABI expects a returned double. See p2_import_call.
 */
#include "boot/dispatch.h"

#include <string.h>

#if !defined(__x86_64__)
#error "the import trampoline is x86-64 SysV only"
#endif

static const uint8_t kTemplate[] = {
    0x48, 0x63, 0xc0,             /* movslq %eax,%rax */
    0x4c, 0x8d, 0x5c, 0x24, 0x08, /* lea 8(%rsp),%r11: the guest's own rsp */
    0x4c, 0x8b, 0x14, 0x24,       /* mov (%rsp),%r10: the guest's return address */
    0x48, 0x83, 0xec, 0x28,       /* sub $0x28,%rsp (keeps 16-byte alignment) */
    0x4c, 0x89, 0x0c, 0x24,       /* mov %r9,(%rsp): 7th argument = a6 */
    0x4c, 0x89, 0x5c, 0x24, 0x08, /* mov %r11,8(%rsp): 8th argument = guest rsp */
    0x4c, 0x89, 0x54, 0x24, 0x10, /* mov %r10,16(%rsp): 9th argument = guest return */
    0x4d, 0x89, 0xc1,             /* mov %r8,%r9 */
    0x49, 0x89, 0xc8,             /* mov %rcx,%r8 */
    0x48, 0x89, 0xd1,             /* mov %rdx,%rcx */
    0x48, 0x89, 0xf2,             /* mov %rsi,%rdx */
    0x48, 0x89, 0xfe,             /* mov %rdi,%rsi */
    0x48, 0x89, 0xc7,             /* mov %rax,%rdi */
    0x49, 0xbb,                   /* movabs $imm64,%r11 */
    0, 0, 0, 0, 0, 0, 0, 0,
    0x41, 0xff, 0xd3,             /* call *%r11 */
    0x49, 0x89, 0xd2,             /* mov %rdx,%r10 */
    0x48, 0x83, 0xc4, 0x30,       /* add $0x30,%rsp: the call's slot and the ret */
    0x41, 0xff, 0xe2,             /* jmp *%r10 */
};

/* Offset of the imm64 field: the instructions before the movabs are
 * 3+5+4+4+4+5+5+3+3+3+3+3+3 = 48 bytes plus the 2-byte movabs opcode = 50.
 * tests/test_dispatch.c calls the emitted code, which is how this stays honest. */
#define P2_DISPATCH_TARGET_AT 50u

typedef char p2_dispatch_fits[sizeof(kTemplate) <= P2_DISPATCH_SIZE ? 1 : -1];

void p2_dispatch_emit(uint8_t *dst, uint64_t target)
{
    memcpy(dst, kTemplate, sizeof(kTemplate));
    memcpy(dst + P2_DISPATCH_TARGET_AT, &target, sizeof(target));
    /* Nothing after the jmp is executed; zero it so a stale byte cannot be read
     * as an instruction if the entry point is ever disassembled by a tool. */
    memset(dst + sizeof(kTemplate), 0, P2_DISPATCH_SIZE - sizeof(kTemplate));
}
