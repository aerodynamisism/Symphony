/* Tests for the import boundary: the generated trampoline and the export
 * registry. The trampoline is machine code, so it is tested by calling it with
 * known arguments and checking every one arrives, in order, with the index and
 * the guest return address intact. The registry is tested against a NID that is
 * documented (ps4libdoc: bzQExy189ZI is _init_env) and against a NID that is
 * not implemented, which must answer NULL rather than a made-up handler. */
#include "boot/dispatch.h"
#include "runtime/modules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int failures;

#define CHECK(cond)                                                                                 \
    do {                                                                                            \
        if (!(cond)) {                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                             \
        }                                                                                           \
    } while (0)

/* What the trampoline should deliver: (index, a1..a6, guest rsp, return address),
 * where the last two describe the guest's own frame at the import site. */
static uint64_t g_seen[9];
static uint64_t g_call_count;

static p2_dispatch_result recorder(uint64_t index, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                   uint64_t a5, uint64_t a6, uint64_t guest_rsp, uint64_t retaddr)
{
    g_seen[0] = index;
    g_seen[1] = a1;
    g_seen[2] = a2;
    g_seen[3] = a3;
    g_seen[4] = a4;
    g_seen[5] = a5;
    g_seen[6] = a6;
    g_seen[7] = retaddr;
    g_seen[8] = guest_rsp;
    g_call_count++;
    /* The continuation comes back in rdx exactly as the real handler returns it:
     * the trampoline continues there, so the second word is the return address. */
    return (p2_dispatch_result){ 0x5a5a5a5aull, retaddr };
}

/* Call the trampoline the way a patched stub does: index in eax, arguments in
 * the six integer registers, and a return address pushed by the call. */
static uint64_t call_trampoline(uint64_t entry, uint64_t index, uint64_t a1, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    static uint64_t args[8];
    args[0] = index;
    args[1] = a1;
    args[2] = a2;
    args[3] = a3;
    args[4] = a4;
    args[5] = a5;
    args[6] = a6;
    args[7] = entry; /* the generated trampoline, which calls the recorder */
    uint64_t ret;
    /* The xmm side is part of the same boundary: the guest's floating-point
     * arguments arrive in xmm0..xmm3, and a double the export returns comes back
     * in xmm0 (xmm1 for a two-double struct). Without it every import returning a
     * double handed the guest a stale register. */
    __asm__ __volatile__(
        "mov 0(%[p]),   %%rax\n\t"
        "mov 8(%[p]),   %%rdi\n\t"
        "mov 16(%[p]),  %%rsi\n\t"
        "mov 24(%[p]),  %%rdx\n\t"
        "mov 32(%[p]),  %%rcx\n\t"
        "mov 40(%[p]),  %%r8\n\t"
        "mov 48(%[p]),  %%r9\n\t"
        "mov 56(%[p]),  %%r11\n\t"
        "call *%%r11\n\t"
        : "=&a"(ret)
        : [p] "r"(args)
        : "rdi", "rsi", "rdx", "rcx", "r8", "r9", "r10", "r11", "cc", "memory");
    return ret;
}

/* The trampoline must hand the guest's callee-saved registers back untouched:
 * the guest keeps loop values in rbx and table bases in r12-r15 across an import
 * call, and the 2026-12-04 boot was reading through a clobbered base ("r14 was
 * r12+rbx+0x30 at the call, but r12 and rbx no longer agreed with r14 at the
 * fault"). This test is the guard for that contract. */
static uint64_t g_callee_saved[5];
static uint64_t g_args8[8];

static uint64_t call_trampoline_callee_saved(uint64_t entry, uint64_t index)
{
    g_args8[0] = index;
    g_args8[1] = 1;
    g_args8[2] = 2;
    g_args8[3] = 3;
    g_args8[4] = 4;
    g_args8[5] = 5;
    g_args8[6] = 6;
    g_args8[7] = entry;
    uint64_t ret;
    /* Every array element is passed as a memory operand, so the compiler needs no
     * register of its own while rbx and r12-r15 are all listed as clobbers. */
    __asm__ __volatile__(
        "mov %[a0], %%rax\n\t"
        "mov %[a1], %%rdi\n\t"
        "mov %[a2], %%rsi\n\t"
        "mov %[a3], %%rdx\n\t"
        "mov %[a4], %%rcx\n\t"
        "mov %[a5], %%r8\n\t"
        "mov %[a6], %%r9\n\t"
        "mov %[a7], %%r11\n\t"
        "mov $0x1111, %%rbx\n\t"
        "mov $0x2222, %%r12\n\t"
        "mov $0x3333, %%r13\n\t"
        "mov $0x4444, %%r14\n\t"
        "mov $0x5555, %%r15\n\t"
        "call *%%r11\n\t"
        "mov %%rbx, %[o0]\n\t"
        "mov %%r12, %[o1]\n\t"
        "mov %%r13, %[o2]\n\t"
        "mov %%r14, %[o3]\n\t"
        "mov %%r15, %[o4]\n\t"
        : "=&a"(ret)
        : [a0] "m"(g_args8[0]), [a1] "m"(g_args8[1]), [a2] "m"(g_args8[2]),
          [a3] "m"(g_args8[3]), [a4] "m"(g_args8[4]), [a5] "m"(g_args8[5]),
          [a6] "m"(g_args8[6]), [a7] "m"(g_args8[7]), [o0] "m"(g_callee_saved[0]),
          [o1] "m"(g_callee_saved[1]), [o2] "m"(g_callee_saved[2]),
          [o3] "m"(g_callee_saved[3]), [o4] "m"(g_callee_saved[4])
        : "rdi", "rsi", "rdx", "rcx", "r8", "r9", "r10", "r11", "rbx", "r12", "r13", "r14",
          "r15", "cc", "memory");
    return ret;
}


static void test_trampoline(void)
{
    void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    if (page == MAP_FAILED)
        return;

    p2_dispatch_emit((uint8_t *)page, (uint64_t)(uintptr_t)&recorder);
    uint64_t ret = call_trampoline((uintptr_t)page, 447, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
    CHECK(g_call_count == 1);
    CHECK(ret == 0x5a5a5a5aull);
    CHECK(g_seen[0] == 447);
    CHECK(g_seen[1] == 0x11);
    CHECK(g_seen[2] == 0x22);
    CHECK(g_seen[3] == 0x33);
    CHECK(g_seen[4] == 0x44);
    CHECK(g_seen[5] == 0x55);
    CHECK(g_seen[6] == 0x66);
    /* The guest return address is inside this test function; a zero or a value
     * outside the program's text would mean the stack argument slot is wrong. */
    CHECK(g_seen[7] != 0);
    CHECK(g_seen[7] > (uint64_t)(uintptr_t)&call_trampoline - (1ull << 30));
    CHECK(g_seen[7] < (uint64_t)(uintptr_t)&call_trampoline + (1ull << 30));
    /* The guest's rsp must point just past the saved return address, so the word
     * below it is the address the trampoline reported and the words above it are
     * where a seventh and later argument would live. */
    CHECK(g_seen[8] != 0);
    CHECK(*(uint64_t *)(uintptr_t)(g_seen[8] - 8) == g_seen[7]);

    /* Callee-saved registers survive the import boundary. */
    ret = call_trampoline_callee_saved((uintptr_t)page, 7);
    CHECK(ret == 0x5a5a5a5aull);
    CHECK(g_callee_saved[0] == 0x1111);
    CHECK(g_callee_saved[1] == 0x2222);
    CHECK(g_callee_saved[2] == 0x3333);
    CHECK(g_callee_saved[3] == 0x4444);
    CHECK(g_callee_saved[4] == 0x5555);

    /* A second call must not see leftovers from the first. */
    uint64_t previous = g_call_count;
    ret = call_trampoline((uintptr_t)page, 1, 0, 0, 0, 0, 0, 0);
    CHECK(g_call_count == previous + 1);
    CHECK(ret == 0x5a5a5a5aull);
    CHECK(g_seen[0] == 1 && g_seen[1] == 0 && g_seen[6] == 0 && g_seen[7] != 0);

    munmap(page, 4096);
}

static void test_registry(void)
{
    /* ps4libdoc 9.00 libc: bzQExy189ZI -> _init_env, encoded 0x6F3404C72D7CF592. */
    const p2_hle_export *e = p2_hle_lookup("libc", 0x6F3404C72D7CF592ull);
    CHECK(e != NULL);
    CHECK(e && strcmp(e->name, "_init_env") == 0);
    /* Operator new, the import the 2026-12-04 boot died on. */
    e = p2_hle_lookup("libc", 0x7C99E9B955416CA9ull);
    CHECK(e != NULL && strcmp(e->name, "_Znwm") == 0);
    /* The same NID in another library must not resolve: a NID is only an ordinal
     * inside its own library. */
    CHECK(p2_hle_lookup("libkernel", 0x7C99E9B955416CA9ull) == NULL);
    CHECK(p2_hle_lookup("libc", 0xDEADBEEFDEADBEEFull) == NULL);
    CHECK(p2_hle_lookup("libc", 0) == NULL);
    CHECK(p2_hle_export_count() > 0);
}

static void test_heap(void)
{
    void *a = p2_heap_alloc(0x58, 16);
    CHECK(a != NULL);
    CHECK(((uintptr_t)a % 16) == 0);
    CHECK(p2_heap_size(a) == 0x58);
    memset(a, 0xa5, 0x58);

    void *b = p2_heap_realloc(a, 0x200);
    CHECK(b != NULL);
    CHECK(((uintptr_t)b % 16) == 0);
    CHECK(p2_heap_size(b) == 0x200);
    CHECK(((unsigned char *)b)[0] == 0xa5 && ((unsigned char *)b)[0x57] == 0xa5);
    p2_heap_free(b);

    void *c = p2_heap_alloc(0x1000, 64);
    CHECK(c != NULL);
    CHECK(((uintptr_t)c % 64) == 0);
    p2_heap_free(c);

    /* free(NULL) is a no-op in C and must stay one here: the game calls
     * delete on null pointers. */
    p2_heap_free(NULL);
}

static void test_guest_pointer_mapping(void)
{
    /* A page that was mapped when checked must not stay "mapped" after munmap:
     * the old per-thread cache accepted an unmapped AJM input buffer and the
     * memcpy faulted at 0x7fc82c864140 (2026-12-17). */
    void *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    if (page == MAP_FAILED)
        return;
    uint64_t a = (uint64_t)(uintptr_t)page;
    CHECK(p2_hle_guest_pointer(a, 16) == 1);
    CHECK(p2_hle_guest_pointer(a + 4096, 16) == 1);
    CHECK(munmap(page, 8192) == 0);
    CHECK(p2_hle_guest_pointer(a, 16) == 0);
    CHECK(p2_hle_guest_pointer(a + 4096, 16) == 0);

    /* A range that starts in a mapped page and ends in an unmapped one is refused. */
    void *two = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(two != MAP_FAILED);
    if (two == MAP_FAILED)
        return;
    uint64_t b = (uint64_t)(uintptr_t)two;
    CHECK(munmap((char *)two + 4096, 4096) == 0);
    CHECK(p2_hle_guest_pointer(b, 4096) == 1);
    CHECK(p2_hle_guest_pointer(b + 4096 - 8, 16) == 0);
    munmap(two, 4096);

    /* A PROT_NONE guard page is mapped (mincore() returns 0) but not readable:
     * the guest heap uses guard pages and an AJM input buffer crossed one, which
     * faulted in the memcpy at 0x7fc82c864140 (2026-12-17). */
    void *guard = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(guard != MAP_FAILED);
    if (guard == MAP_FAILED)
        return;
    CHECK(mprotect((char *)guard + 4096, 4096, PROT_NONE) == 0);
    uint64_t g = (uint64_t)(uintptr_t)guard;
    CHECK(p2_hle_guest_pointer(g, 4096) == 1);
    CHECK(p2_hle_guest_pointer(g, 8192) == 0);
    CHECK(p2_hle_guest_pointer(g + 4096, 16) == 0);
    CHECK(p2_hle_guest_pointer(g + 4096 - 8, 16) == 0);
    munmap(guard, 8192);
}

int main(void)
{
    test_trampoline();
    test_registry();
    test_heap();
    test_guest_pointer_mapping();
    if (failures) {
        fprintf(stderr, "test_dispatch: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_dispatch: ok\n");
    return 0;
}
