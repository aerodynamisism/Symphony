/* SELF (signed ELF) wrapper, as shipped in a dumped eboot.bin.
 *
 * A PS4 executable is an ELF wrapped in a SELF container: a 32-byte header, a
 * table of entries that carry the segment offsets and sizes, then the inner ELF
 * header and program headers. A dump produced by a decrypted-PKG tool already
 * carries plaintext segments, so only the container has to be walked here; the
 * keys and signatures are not involved.
 */
#ifndef P2_LOADER_SELF_H
#define P2_LOADER_SELF_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define P2_SELF_MAGIC 0x1D3D154Fu
#define P2_SELF_MAX_ENTRIES 32

typedef struct {
    uint32_t id;        /* segment id from the entry properties word */
    uint64_t offset;    /* offset of the segment data in the container */
    uint64_t file_size; /* bytes present in the file */
    uint64_t mem_size;  /* bytes the segment occupies in guest memory */
} p2_self_entry;

typedef struct {
    int is_self;         /* 0 when the file is already a plain ELF */
    uint8_t version;
    uint8_t mode;
    uint8_t endian;
    uint8_t attr;
    uint32_t key_type;
    uint16_t header_len;
    uint16_t meta_len;
    uint64_t file_len;
    uint16_t entry_count;
    uint64_t elf_offset; /* offset of the inner ELF header */
    p2_self_entry entries[P2_SELF_MAX_ENTRIES];
} p2_self_info;

/* Reads the container header. Returns 0 on success, -1 on failure with a
 * message in err. Accepts either a SELF or a bare ELF file. */
int p2_self_read(FILE *file, p2_self_info *out, char *err, size_t err_len);

#endif /* P2_LOADER_SELF_H */
