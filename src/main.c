/* p2probe — load a Peggle 2 dump far enough to prove the pieces fit.
 *
 * It walks the SELF container, reads the inner ELF's program headers, checks
 * that the data the game opens at startup is where the port expects it, and
 * reports what the runtime will have to serve. It does not execute game code:
 * that lands with the runtime and the renderer (docs/ROADMAP.md).
 *
 * Exit codes: 0 ready, 1 usage, 2 not a usable dump, 3 data files missing.
 */
#include "loader/elf.h"
#include "loader/self.h"
#include "runtime/runtime.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

static const char *pf_flags(uint32_t flags, char buf[4])
{
    buf[0] = (flags & P2_PF_R) ? 'r' : '-';
    buf[1] = (flags & P2_PF_W) ? 'w' : '-';
    buf[2] = (flags & P2_PF_X) ? 'x' : '-';
    buf[3] = '\0';
    return buf;
}

static int is_directory(const char *path)
{
#if defined(_WIN32)
    struct _stat st;
    return _stat(path, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    char err[256] = {0};
    char path[P2_PATH_MAX];

    if (argc != 2) {
        fprintf(stderr, "usage: p2probe <game-dir>   (the folder with eboot.bin)\n");
        return 1;
    }

    p2_runtime rt;
    if (p2_runtime_init(&rt, argv[1]) != 0) {
        fprintf(stderr, "p2probe: %s is not a game folder (no sce_sys/param.sfo)\n", argv[1]);
        return 2;
    }
    printf("game folder   %s\n", rt.game_dir);

    if (!p2_runtime_resolve(&rt, "/app0/eboot.bin", path, sizeof(path))) {
        fprintf(stderr, "p2probe: cannot map /app0/eboot.bin\n");
        return 2;
    }
    FILE *eboot = fopen(path, "rb");
    if (!eboot) {
        fprintf(stderr, "p2probe: cannot open %s\n", path);
        return 2;
    }

    p2_self_info self;
    if (p2_self_read(eboot, &self, err, sizeof(err)) != 0) {
        fprintf(stderr, "p2probe: eboot.bin: %s\n", err);
        fclose(eboot);
        return 2;
    }
    printf("eboot.bin     %s, %llu bytes\n", self.is_self ? "SELF" : "ELF",
           (unsigned long long)self.file_len);
    if (self.is_self)
        printf("  container   v%u mode=%u attr=0x%02x, %u entries, inner ELF at 0x%llx\n", self.version,
               self.mode, self.attr, self.entry_count, (unsigned long long)self.elf_offset);

    p2_elf_info elf;
    if (p2_elf_read(eboot, self.elf_offset, &elf, err, sizeof(err)) != 0) {
        fprintf(stderr, "p2probe: eboot.bin: %s\n", err);
        fclose(eboot);
        return 2;
    }
    fclose(eboot);

    if (elf.machine != 0x3e) {
        fprintf(stderr, "p2probe: expected an x86-64 executable, got e_machine 0x%x\n", elf.machine);
        return 2;
    }
    printf("  entry       0x%llx, %u program headers\n", (unsigned long long)elf.entry, elf.ph_count);

    uint64_t span = 0;
    for (uint16_t i = 0; i < elf.ph_count; i++) {
        const p2_segment *seg = &elf.segments[i];
        char flags[4];
        if (seg->type != P2_PT_LOAD && seg->type != P2_PT_TLS && seg->type != P2_PT_DYNAMIC)
            continue;
        printf("  %-8s off=0x%08llx vaddr=0x%08llx filesz=0x%llx memsz=0x%llx %s\n",
               seg->type == P2_PT_LOAD ? "LOAD" : seg->type == P2_PT_TLS ? "TLS" : "DYNAMIC",
               (unsigned long long)seg->offset, (unsigned long long)seg->vaddr,
               (unsigned long long)seg->file_size, (unsigned long long)seg->mem_size,
               pf_flags(seg->flags, flags));
        if (seg->type == P2_PT_LOAD && seg->vaddr + seg->mem_size > span)
            span = seg->vaddr + seg->mem_size;
    }
    printf("guest span   0x%llx bytes (arena to reserve)\n", (unsigned long long)span);

    int missing = 0;
    if (!p2_runtime_resolve(&rt, "/app0/game_data/main.rsb", path, sizeof(path))) {
        fprintf(stderr, "p2probe: cannot map /app0/game_data/main.rsb\n");
        return 3;
    }
    long rsb = file_size(path);
    if (rsb < 0) {
        fprintf(stderr, "p2probe: missing %s\n", path);
        missing = 1;
    } else {
        printf("assets       main.rsb present, %ld bytes\n", rsb);
    }

    /* Add-ons live in a DLC/ folder beside the game folder, one directory per
     * add-on; the runtime reports them through libSceAppContent (phase M5). */
    char dlc[P2_PATH_MAX + 8]; /* game_dir plus the suffix, without truncation */
    snprintf(dlc, sizeof(dlc), "%s/../DLC", rt.game_dir);
    printf("add-ons      %s\n", is_directory(dlc) ? "DLC/ present beside the game folder" : "none beside the game folder");

    if (missing) {
        fprintf(stderr, "p2probe: the dump is incomplete\n");
        return 3;
    }
    printf("result       dump is usable (load, check: ok)\n");
    return 0;
}
