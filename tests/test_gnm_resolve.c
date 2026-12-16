/* The GPU address resolver must not truncate a 64-bit direct-pool address to 32 bits
 * and match it against the guest heap.
 *
 * The engine hands the GPU full pool addresses for shader code (the pointer
 * sceKernelMapDirectMemory returned, e.g. 0x6001fcffff08). A heap block whose low 32
 * bits happen to equal the pool address's low bits would answer with unrelated bytes
 * if the resolver fell back to the heap by the truncated word. The VS trampoline at
 * 0x6001fcffff08 sits 248 bytes before the end of the type-3 pool, so a 4096-byte
 * probe runs past the mapped end; the caller shrinks the probe until the pool covers
 * it. This test builds that exact shape: a heap block and a mapped pool window whose
 * low 32 bits match, then checks that
 *   - the 64-bit address resolves to the pool bytes, not the heap block;
 *   - a probe that runs past the mapped end returns NULL, not the heap block;
 *   - shrinking the probe to the bytes inside the window resolves again.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/modules.h"
#include "gnm_test_hooks.h"

#define CHECK(c)                                                                      \
    do {                                                                              \
        if (!(c)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);              \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

#define NID_ALLOC_DIRECT 0xAD35F0EB9C662C80ull
#define NID_MAP_DIRECT 0x2FF4372C48C86E00ull

int main(void)
{
    const p2_hle_export *alloc = p2_hle_lookup("libkernel", NID_ALLOC_DIRECT);
    const p2_hle_export *map = p2_hle_lookup("libkernel", NID_MAP_DIRECT);
    CHECK(alloc && strcmp(alloc->name, "sceKernelAllocateDirectMemory") == 0);
    CHECK(map && strcmp(map->name, "sceKernelMapDirectMemory") == 0);

    /* A guest heap block large enough to cover the truncated probe. */
    const size_t heap_size = 0x10000u;
    unsigned char *heap = (unsigned char *)p2_heap_alloc(heap_size, 16);
    CHECK(heap != NULL);
    memset(heap, 0xAA, heap_size);
    const uint32_t low = (uint32_t)(uintptr_t)heap;

    /* Pick the pool whose base has the same low 32 bits as the heap block, and the
     * offset that makes the pool address's low 32 bits equal the heap block's. */
    const unsigned type = (low >= 0x80000000u) ? 3u : 0u;
    const uint64_t pool_base = 0x600000000000ull + (uint64_t)type * 0x80000000ull;
    const uint32_t base_low = (uint32_t)pool_base;
    const uint32_t offset = (low - base_low) & 0xFFFFFFFFu;
    const uint32_t off_aligned = offset & ~0x3FFFu;
    const uint32_t d = offset - off_aligned;
    const uint32_t window_len = d + 0x2000u; /* covers the 4096-byte probe from offset */

    uint64_t phys = 0;
    uint64_t rc = alloc->fn(off_aligned, (uint64_t)off_aligned + window_len, window_len, 0x4000u,
                            type, (uint64_t)(uintptr_t)&phys);
    CHECK(rc == 0);
    CHECK(phys == off_aligned);

    uint64_t mapped_addr = 0;
    rc = map->fn((uint64_t)(uintptr_t)&mapped_addr, window_len, 0, 0, off_aligned, 0);
    CHECK(rc == 0);

    uint64_t host = 0, mapped = 0;
    int fixed = 0;
    CHECK(p2_direct_pool_info(type, &host, NULL, &mapped, &fixed));
    if (!fixed || host != pool_base) {
        /* The fixed reservation was unavailable, so the low bits do not line up. */
        printf("test_gnm_resolve: skipped (pool type %u is not at its fixed address)\n", type);
        p2_heap_free(heap);
        return 0;
    }
    CHECK(mapped_addr == pool_base + off_aligned);

    /* The pool address whose low 32 bits equal the heap block's. */
    const uint64_t A = pool_base + offset;
    CHECK((uint32_t)A == low);
    *(volatile uint32_t *)(uintptr_t)A = 0x11223344u;

    /* Precondition: the truncated word alone would match the heap block. */
    CHECK(p2_heap_resolve_gpu((uint32_t)A, 4096u) == (void *)heap);

    /* The 64-bit address resolves to the pool bytes, not the heap block. */
    const uint8_t *p = p2_gnm_resolve_for_test(A, 4096u);
    CHECK(p == (const uint8_t *)(uintptr_t)A);
    uint32_t word = 0;
    memcpy(&word, p, sizeof word);
    CHECK(word == 0x11223344u);

    /* The 32-bit form still resolves through the pool. */
    CHECK(p2_gnm_resolve_for_test((uint32_t)A, 4096u) == (const uint8_t *)(uintptr_t)A);

    /* A probe that starts 8 bytes before the mapped end runs past it: the direct
     * resolver refuses it, and the 64-bit resolver must return NULL instead of
     * truncating to the heap block. */
    const uint64_t A2 = pool_base + off_aligned + window_len - 8u;
    CHECK((uint32_t)A2 == low + 0x2000u - 8u);
    CHECK(p2_direct_resolve(A2, 4096u) == NULL);
    CHECK(p2_heap_resolve_gpu((uint32_t)A2, 4096u) == (void *)(heap + 0x2000u - 8u));
    CHECK(p2_gnm_resolve_for_test(A2, 4096u) == NULL);

    /* Shrinking the probe to the bytes inside the window resolves again. */
    CHECK(p2_gnm_resolve_for_test(A2, 8u) == (const uint8_t *)(uintptr_t)A2);

    p2_heap_free(heap);
    printf("test_gnm_resolve: ok\n");
    return 0;
}
