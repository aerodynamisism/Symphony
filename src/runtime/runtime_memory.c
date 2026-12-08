/* Guest address space.
 *
 * The eboot links at address 0 and expects its segments where the ELF says
 * (first PT_LOAD at 0x0, second near 0x00c04000 with a ~9 MiB .bss). The port
 * therefore reserves one contiguous arena and maps the prepared image into it,
 * so guest pointers stay valid host pointers — the game's structures contain
 * absolute addresses that the GPU and the HLE both dereference.
 *
 * See docs/MEMORY.md for the full model and why an identity mapping is the
 * only affordable choice on x86-64.
 */
#include "runtime/runtime.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

void *p2_guest_arena_reserve(size_t bytes)
{
    if (bytes == 0)
        return NULL;
#if defined(_WIN32)
    return VirtualAlloc(NULL, bytes, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *p = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

int p2_guest_arena_commit(void *base, size_t offset, size_t bytes, int writable)
{
    if (!base)
        return -1;
#if defined(_WIN32)
    (void)offset;
    DWORD protect = writable ? PAGE_READWRITE : PAGE_READONLY;
    return VirtualAlloc((char *)base + offset, bytes, MEM_COMMIT, protect) ? 0 : -1;
#else
    int prot = PROT_READ | (writable ? PROT_WRITE : 0);
    return mprotect((char *)base + offset, bytes, prot);
#endif
}

void p2_guest_arena_release(void *base, size_t bytes)
{
    if (!base)
        return;
#if defined(_WIN32)
    (void)bytes;
    VirtualFree(base, 0, MEM_RELEASE);
#else
    munmap(base, bytes);
#endif
}
