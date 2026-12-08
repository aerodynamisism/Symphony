/* sceKernelVirtualQuery: the 72-byte answer the engine's memory manager validates.
 *
 * The guest calls this once per run and then reads two fields of the answer: bit 1 of the
 * flag byte at +0x20 (`is_direct`) and the memory type at +0x1c. A wrong layout would put
 * those bits somewhere else and the guest would reject its own memory -- so the offsets are
 * pinned here, together with the error answers and the "not direct memory" case that must
 * NOT claim to be direct.
 *
 * The direct-memory pool case needs a booted run (the pools are reserved by the allocator
 * during boot), so it is checked live in docs/BOOTLOG.md and not here.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/modules.h"

/* Not assert(): the build defines NDEBUG. A failing check must fail the test. */
#define CHECK(c)                                                                      \
    do {                                                                              \
        if (!(c)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);              \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

#define EACCES 0x80020002ull
#define EINVAL 0x80020016ull

/* The offsets the guest itself reads, from its disassembly at 0x408e5aa1/0x408e5aa7. */
#define OFF_MTYPE 0x1c
#define OFF_FLAGS 0x20

static int test_export_is_bound(void)
{
    const p2_hle_export *e = p2_hle_lookup("libkernel", 0xAD58D1BC72745FA7ull);
    CHECK(e && strcmp(e->name, "sceKernelVirtualQuery") == 0);
    return 0;
}

static int test_unmapped_address_is_refused(void)
{
    const p2_hle_export *e = p2_hle_lookup("libkernel", 0xAD58D1BC72745FA7ull);
    CHECK(e != NULL);
    unsigned char info[0x48];
    memset(info, 0xAA, sizeof(info));
    /* 0x1000 is below the runtime's own lower bound for guest memory. */
    CHECK(e->fn(0x1000, 0, (uint64_t)(uintptr_t)info, sizeof(info), 0, 0) == EACCES);
    return 0;
}

static int test_size_argument_is_validated(void)
{
    const p2_hle_export *e = p2_hle_lookup("libkernel", 0xAD58D1BC72745FA7ull);
    CHECK(e != NULL);
    unsigned char info[0x48];
    CHECK(e->fn(0x1000, 0, (uint64_t)(uintptr_t)info, 0x47, 0, 0) == EINVAL);
    CHECK(e->fn(0, 0, 0, sizeof(info), 0, 0) == EINVAL);
    return 0;
}

/* Ordinary mapped memory is described, and it must not claim to be direct memory: the
 * guest's own check asks for `is_direct`, so a wrong yes here is how a heap pointer gets
 * treated as a GPU pool offset. */
static int test_ordinary_memory_is_flexible_not_direct(void)
{
    const p2_hle_export *e = p2_hle_lookup("libkernel", 0xAD58D1BC72745FA7ull);
    CHECK(e != NULL);
    unsigned char target[64];
    unsigned char info[0x48];
    memset(info, 0xAA, sizeof(info));
    const uint64_t addr = (uint64_t)(uintptr_t)target;
    CHECK(e->fn(addr, 0, (uint64_t)(uintptr_t)info, sizeof(info), 0, 0) == 0);

    uint64_t start = 0, end = 0;
    int32_t mtype = -1;
    unsigned char flags = 0xff;
    memcpy(&start, info + 0x00, 8);
    memcpy(&end, info + 0x08, 8);
    memcpy(&mtype, info + OFF_MTYPE, 4);
    memcpy(&flags, info + OFF_FLAGS, 1);

    CHECK(start <= addr && addr < end);
    CHECK((end - start) == 0x1000);          /* the one page this runtime commits */
    CHECK(mtype == 0);                       /* ORBIS_KERNEL_WB_ONION */
    CHECK((flags & 0x01) != 0);              /* is_flexible */
    CHECK((flags & 0x02) == 0);              /* is_direct: not a pool */
    CHECK((flags & 0x10) != 0);              /* is_committed */
    /* The tail of the struct is the name, and this runtime names no ranges. */
    CHECK(info[0x28] == 0);
    return 0;
}

int main(void)
{
    if (test_export_is_bound())
        return 1;
    if (test_unmapped_address_is_refused())
        return 1;
    if (test_size_argument_is_validated())
        return 1;
    if (test_ordinary_memory_is_flexible_not_direct())
        return 1;
    printf("test_virtualquery: ok\n");
    return 0;
}
