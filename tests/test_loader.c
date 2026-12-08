/* Unit tests for the loader: a synthetic SELF container with an ELF inside.
 * The real dump is not needed, and must not be needed, to test the parser. */
#include "loader/elf.h"
#include "loader/self.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                                                 \
    do {                                                                                            \
        if (!(cond)) {                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                             \
        }                                                                                           \
    } while (0)

static void put16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, uint32_t v)
{
    put16(p, (uint16_t)(v & 0xffff));
    put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(unsigned char *p, uint64_t v)
{
    put32(p, (uint32_t)(v & 0xffffffffu));
    put32(p + 4, (uint32_t)(v >> 32));
}

/* Layout of a real container: 32-byte header, 32 bytes per entry, then the
 * inner ELF header — 32 + 8 * 32 == 0x120 on the shipping eboot. */
#define SELF_HEADER 32u
#define SELF_ENTRY 32u
#define ELF_AT 0x120u
#define PH_AT 0x200u

static unsigned char *make_container(size_t *out_size)
{
    const size_t size = 0x400;
    unsigned char *buf = calloc(1, size);
    if (!buf)
        return NULL;

    put32(buf + 0, P2_SELF_MAGIC);
    buf[4] = 0;    /* version */
    buf[5] = 1;    /* mode: fake/decrypted */
    buf[6] = 1;    /* little endian */
    buf[7] = 0x12; /* attr */
    put32(buf + 8, 0x101);
    put16(buf + 12, 0x400); /* header length */
    put16(buf + 14, 0x3d0); /* meta length */
    put64(buf + 16, size);
    put16(buf + 24, 2); /* two entries */

    /* entry 0 */
    put64(buf + SELF_HEADER + 0, 1);      /* props: id 1, no flags */
    put64(buf + SELF_HEADER + 8, 0x4000); /* offset */
    put64(buf + SELF_HEADER + 16, 0x1000);
    put64(buf + SELF_HEADER + 24, 0x1000);
    /* entry 1 */
    put64(buf + SELF_HEADER + SELF_ENTRY + 0, 2);
    put64(buf + SELF_HEADER + SELF_ENTRY + 8, 0x5000);
    put64(buf + SELF_HEADER + SELF_ENTRY + 16, 0x2000);
    put64(buf + SELF_HEADER + SELF_ENTRY + 24, 0x3000);

    unsigned char *eh = buf + ELF_AT;
    memcpy(eh, "\x7f" "ELF", 4);
    eh[4] = 2; /* ELF64 */
    eh[5] = 1; /* little endian */
    eh[6] = 1; /* version */
    put16(eh + 16, 2);              /* ET_EXEC */
    put16(eh + 18, 0x3e);           /* x86-64 */
    put64(eh + 24, 0x123456);       /* entry */
    put64(eh + 32, PH_AT - ELF_AT); /* program headers, relative to the ELF */
    put16(eh + 54, 56);             /* program header entry size */
    put16(eh + 56, 1);              /* one program header */

    unsigned char *ph = buf + PH_AT;
    put32(ph + 0, P2_PT_LOAD);
    put32(ph + 4, P2_PF_R | P2_PF_X);
    put64(ph + 8, 0x4000);
    put64(ph + 16, 0x0);
    put64(ph + 32, 0xc00);
    put64(ph + 40, 0x1500);
    put64(ph + 48, 0x4000);

    *out_size = size;
    return buf;
}

static FILE *temp_file(const unsigned char *data, size_t size)
{
    FILE *f = tmpfile();
    if (!f)
        return NULL;
    if (fwrite(data, 1, size, f) != size) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    return f;
}

int main(void)
{
    size_t size = 0;
    unsigned char *buf = make_container(&size);
    if (!buf) {
        fprintf(stderr, "cannot allocate test container\n");
        return 1;
    }

    FILE *f = temp_file(buf, size);
    if (!f) {
        fprintf(stderr, "cannot create temp file\n");
        free(buf);
        return 1;
    }

    char err[256] = {0};
    p2_self_info self;
    printf("self\n");
    CHECK(p2_self_read(f, &self, err, sizeof(err)) == 0);
    CHECK(self.is_self == 1);
    CHECK(self.entry_count == 2);
    CHECK(self.elf_offset == ELF_AT);
    CHECK(self.entries[0].id == 1);
    CHECK(self.entries[0].offset == 0x4000);
    CHECK(self.entries[0].file_size == 0x1000);
    CHECK(self.entries[1].offset == 0x5000);
    CHECK(self.entries[1].mem_size == 0x3000);

    p2_elf_info elf;
    printf("elf\n");
    CHECK(p2_elf_read(f, self.elf_offset, &elf, err, sizeof(err)) == 0);
    CHECK(elf.machine == 0x3e);
    CHECK(elf.entry == 0x123456);
    CHECK(elf.ph_count == 1);
    CHECK(elf.segments[0].type == P2_PT_LOAD);
    CHECK(elf.segments[0].file_size == 0xc00);
    CHECK(elf.segments[0].mem_size == 0x1500);
    CHECK(elf.segments[0].flags == (P2_PF_R | P2_PF_X));

    fclose(f);
    free(buf);

    printf("reject\n");
    f = tmpfile();
    CHECK(f != NULL);
    if (f) {
        fputs("not an executable", f);
        rewind(f);
        p2_self_info junk;
        CHECK(p2_self_read(f, &junk, err, sizeof(err)) != 0);
        fclose(f);
    }

    if (failures) {
        fprintf(stderr, "%d loader check(s) failed\n", failures);
        return 1;
    }
    printf("loader: all checks passed\n");
    return 0;
}
