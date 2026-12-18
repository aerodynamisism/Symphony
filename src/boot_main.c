/* p2boot — run the game's entry point and report the first thing it needs.
 *
 * This is the phase-M1 harness: it proves the executable loads and executes,
 * names the guest address of the first fault or the syscalls the game's libc
 * issues, and does nothing else. It is not playable and does not pretend to be.
 */
#include "boot/boot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(void)
{
    fprintf(stderr,
            "usage: p2boot <game-dir> [--play] [--timeout N] [--layout derived|BASE] [--check]\n"
            "\n"
            "  Maps eboot.bin where it was linked and calls its entry point with the\n"
            "  reference loader's contract (params block, 8 MiB guest stack, exit\n"
            "  callback, FS = guest TCB). Every PS4 syscall is trapped and answered\n"
            "  with ENOSYS; faults are reported with their guest address, rip and\n"
            "  frame chain. --layout overrides the container base (file = guest + BASE)\n"
            "  for comparison; the default is derived from the SELF entry table.\n"
            "  --check only maps. --play runs interactively in a Vulkan window with\n"
            "  live keyboard/gamepad input, GPU presentation and no timeout (unless\n"
            "  --timeout N is also given).\n");
}

int main(int argc, char **argv)
{
    const char *game_dir = NULL;
    int timeout = 5;
    int timeout_given = 0;
    int play = 0;
    int check_only = 0;
    uint64_t layout_base = P2_LAYOUT_DERIVED;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check_only = 1;
        } else if (strcmp(argv[i], "--play") == 0) {
            play = 1;
        } else if (strcmp(argv[i], "--layout") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "derived") != 0)
                layout_base = strtoull(v, NULL, 0);
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout = atoi(argv[++i]);
            timeout_given = 1;
        } else if (argv[i][0] == '-') {
            usage();
            return 1;
        } else if (!game_dir) {
            game_dir = argv[i];
        } else {
            usage();
            return 1;
        }
    }
    if (!game_dir) {
        usage();
        return 1;
    }

    p2_image img;
    char err[256] = {0};
    if (p2_image_map(game_dir, layout_base, &img, err, sizeof(err)) != 0) {
        fprintf(stderr, "p2boot: %s\n", err);
        return 2;
    }

    printf("image        guest 0x0..0x%llx loaded at host 0x%llx (guest+0x%llx)\n",
           (unsigned long long)img.span, (unsigned long long)(uintptr_t)img.base,
           (unsigned long long)(uintptr_t)img.base);
    printf("             %s, %u relocation(s) applied\n",
           img.has_dynlib ? "import tables read" : "no import tables", img.relocs);
    printf("layout       file = guest + 0x%llx (%s)\n", (unsigned long long)img.image_base,
           img.layout);
    printf("entry        0x%llx\n", (unsigned long long)img.entry);
    printf("guest stack  0x%llx..0x%llx, TCB 0x%llx\n",
           (unsigned long long)(uintptr_t)img.stack,
           (unsigned long long)((uintptr_t)img.stack + img.stack_size),
           (unsigned long long)(uintptr_t)img.tcb);
    for (uint16_t i = 0; i < img.elf.ph_count; i++) {
        const p2_segment *seg = &img.elf.segments[i];
        if (seg->type != P2_PT_LOAD)
            continue;
        printf("  LOAD       vaddr=0x%08llx memsz=0x%llx %s\n", (unsigned long long)seg->vaddr,
               (unsigned long long)seg->mem_size, seg->flags & P2_PF_X ? "rx" : "rw");
    }

    if (check_only) {
        p2_image_unmap(&img);
        printf("result       image maps cleanly\n");
        return 0;
    }

    if (play) {
        /* Player mode: translated Vulkan draws straight to a window swapchain; the CPU
         * software compositor is off, and the run has no timeout until the window closes or
         * the guest exits (docs/ARCHITECTURE.md, docs/MODULES.md). */
        setenv("P2_GPU_BACKEND", "1", 1);
        setenv("P2_GPU_COMPOSE", "0", 1);
        setenv("P2_GPU_WINDOW", "1", 1);
        if (!timeout_given)
            timeout = 0;
    }

    p2_boot_run(&img, timeout);
    p2_image_unmap(&img);
    return 0;
}
