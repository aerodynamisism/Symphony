/* ELF64 program headers of the (inner) eboot ELF. Sections are not needed to
 * run the game: everything the loader maps comes from PT_LOAD. */
#ifndef P2_LOADER_ELF_H
#define P2_LOADER_ELF_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define P2_MAX_SEGMENTS 32

#define P2_PT_LOAD 1u
#define P2_PT_DYNAMIC 2u
#define P2_PT_INTERP 3u
#define P2_PT_TLS 7u
/* Points at .eh_frame_hdr; the C++ exception path needs the .eh_frame it names
 * (src/runtime/modules/ehexcept.c). */
#define P2_PT_GNU_EH_FRAME 0x6474e550u

#define P2_PF_X 1u
#define P2_PF_W 2u
#define P2_PF_R 4u

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t file_size;
    uint64_t mem_size;
    uint64_t align;
} p2_segment;

typedef struct {
    uint16_t machine; /* 0x3e is x86-64 */
    uint64_t entry;   /* guest entry point */
    uint16_t ph_count;
    p2_segment segments[P2_MAX_SEGMENTS];
} p2_elf_info;

/* Reads the ELF header and program headers that start at base. */
int p2_elf_read(FILE *file, uint64_t base, p2_elf_info *out, char *err, size_t err_len);

#endif /* P2_LOADER_ELF_H */
