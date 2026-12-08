#include "loader/elf.h"

#include <string.h>

static void set_err(char *err, size_t err_len, const char *what)
{
    if (err && err_len)
        snprintf(err, err_len, "%s", what);
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

int p2_elf_read(FILE *file, uint64_t base, p2_elf_info *out, char *err, size_t err_len)
{
    unsigned char eh[64];
    unsigned char ph[56];

    if (!file || !out) {
        set_err(err, err_len, "no file");
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (fseek(file, (long)base, SEEK_SET) != 0 || fread(eh, 1, sizeof(eh), file) != sizeof(eh)) {
        set_err(err, err_len, "cannot read ELF header");
        return -1;
    }
    if (memcmp(eh, "\x7f" "ELF", 4) != 0) {
        set_err(err, err_len, "no ELF magic");
        return -1;
    }
    if (eh[4] != 2 || eh[5] != 1) {
        /* Only ELF64 little-endian is a PS4 executable. */
        set_err(err, err_len, "not ELF64 little-endian");
        return -1;
    }

    out->machine = rd16(eh + 18);
    out->entry = rd64(eh + 24);
    uint64_t phoff = rd64(eh + 32);
    uint16_t phentsize = rd16(eh + 54);
    uint16_t phnum = rd16(eh + 56);
    if (phentsize < sizeof(ph)) {
        set_err(err, err_len, "program header entry too small");
        return -1;
    }
    if (phnum > P2_MAX_SEGMENTS) {
        set_err(err, err_len, "too many program headers");
        return -1;
    }
    out->ph_count = phnum;

    for (uint16_t i = 0; i < phnum; i++) {
        long at = (long)(base + phoff + (uint64_t)i * phentsize);
        if (fseek(file, at, SEEK_SET) != 0 || fread(ph, 1, sizeof(ph), file) != sizeof(ph)) {
            set_err(err, err_len, "cannot read program header");
            return -1;
        }
        p2_segment *seg = &out->segments[i];
        seg->type = rd32(ph);
        seg->flags = rd32(ph + 4);
        seg->offset = rd64(ph + 8);
        seg->vaddr = rd64(ph + 16);
        seg->file_size = rd64(ph + 32);
        seg->mem_size = rd64(ph + 40);
        seg->align = rd64(ph + 48);
    }
    return 0;
}
