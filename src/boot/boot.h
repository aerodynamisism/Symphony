/* Boot harness: map the game image where it was linked and jump into it.
 *
 * The executable is ET_EXEC at address 0 with no relocations, so the mapping
 * has to be an identity mapping — a guest pointer must stay a valid host
 * pointer. Linux refuses to map page 0 (vm.mmap_min_addr), so the first 64 KiB
 * stay unmapped and everything from 0x10000 up is mapped at its own address.
 *
 * Nothing here implements PS4 behaviour. The point of this stage is to learn
 * what the game does first: every syscall is trapped and logged, every fault is
 * reported with the guest address it happened at (docs/ROADMAP.md, phase M1).
 */
#ifndef P2_BOOT_BOOT_H
#define P2_BOOT_BOOT_H

#include <stddef.h>
#include <stdint.h>

#include "loader/dynlib.h"
#include "loader/elf.h"

#define P2_BOOT_LOW 0x10000u /* guest addresses below this cannot be mapped */
#define P2_MAX_GOT_LINKS 1024u

/* The guest's FS base (its TCB). A thread this runtime starts for the game has to
 * enter guest code with the same FS the main thread runs with. */
uint64_t p2_guest_fs_get(void);
/* Refuses a guest call made while the GNM submission path is running. The guest calls imports
 * from its own thread with its own stack and FS base; a guest function called back from inside
 * the submission does not have that context, and calling one there crashed the port with a
 * SIGSEGV inside p2_import_call at a host stack guard page (measured 2026-12-11). The lock turns
 * that crash into a refused call with one diagnostic line. */
void p2_guest_call_lock(int on);
uint64_t p2_guest_last_rbp(void);
/* The guest return address of the import currently being served, 0 outside a call. */
uint64_t p2_guest_active_caller(void);
/* lib.name(args) from guest 0x... of the import in flight, empty outside a call. */
const char *p2_guest_active_import(void);
/* A per-thread guest TCB (fs: block) with the canary at +0x28; 0 when the pool is full. */
uint64_t p2_guest_tcb_alloc(void);
uint64_t p2_guest_tcb_pool_end(void);
void p2_guest_fs_set(uint64_t value);
/* Switch to a guest TCB and remember the host TLS base to come back to (no gettid
 * later). Use this instead of p2_guest_fs_set for a TCB the runtime handed out. */
void p2_guest_fs_enter(uint64_t guest_fs);
/* FS base of the calling host thread; a guest thread body restores this before
 * it returns so libc's thread-exit path runs on the host's own TLS. */
uint64_t p2_host_fs_get(void);
void p2_host_fs_capture(void);

typedef struct {
    uint8_t *base;      /* host address that is guest address 0 */
    size_t span;        /* mapped bytes (guest 0 .. span) */
    uint64_t mapped_low;/* first guest address actually mapped (0: all of it is) */
    uint64_t image_base;/* container offset of guest address 0 (file = guest + base) */
    const char *layout; /* how image_base was chosen */
    uint64_t entry;
    size_t bytes_skipped; /* image bytes that fell below mapped_low */
    void *stack;          /* guest main-thread stack */
    size_t stack_size;
    void *tcb;            /* guest thread control block (FS base) */
    int has_dynlib;
    p2_dynlib dynlib;     /* import tables, for naming what the game calls */
    unsigned relocs;      /* RELA relocations applied to the loaded image */
    /* GOT slot -> patched stub, host addresses, recorded while patching. */
    struct {
        uint64_t slot;
        uint64_t stub;
    } got[P2_MAX_GOT_LINKS];
    unsigned got_count;
    unsigned got_linked;
    p2_elf_info elf;
} p2_image;

/* Container layout override: 0 derives it the way the reference loader does
 * (SELF entry whose properties index PT_LOAD 0), or pass an explicit base. */
#define P2_LAYOUT_DERIVED 0u

/* Maps the game image from the dump. Returns 0 on success. */
int p2_image_map(const char *game_dir, uint64_t layout_base, p2_image *img, char *err, size_t err_len);
void p2_image_unmap(p2_image *img);

/* Rewrites every PS4 import stub in the image so a call to it reaches the HLE
 * dispatcher instead of jumping through a GOT slot that nothing has filled in.
 * Returns the number of stubs patched, or -1 with a message. */
int p2_boot_patch_imports(p2_image *img, char *err, size_t err_len);

/* Installs the fault and syscall handlers, then enters the game's entry point
 * with the reference loader's contract: a params block in rdi, an exit callback
 * in rsi, a fresh guest stack, and FS pointing at a guest TCB. Only returns if
 * the entry point returns instead of calling the exit callback. */
void p2_boot_run(p2_image *img, int timeout_seconds);

/* Reports where a guest address (a host address in the image) lives. */
const char *p2_guest_label(const p2_image *img, uint64_t addr, char *buf, size_t buf_len);

/* Per-address report limit for P2_BREAK_GUEST. Kept here so the parser and its
 * boundary cases can be tested without entering a guest image. */
unsigned p2_break_hit_cap(const char *text);

#endif /* P2_BOOT_BOOT_H */
