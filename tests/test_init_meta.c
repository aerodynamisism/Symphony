/* The module's own initialisation metadata, read by the loader.
 *
 * The dynamic table in this image is located by its shape (STRTAB, STRSZ, SYMTAB, SYMTABSZ in
 * sequence), and the module's init metadata lives in it as DT_INIT (tag 12), DT_INIT_ARRAY (25) and
 * DT_INIT_ARRAYSZ (27). Measured on the real image (`out/logs/hh1.log`): DT_INIT 0x20 (guest
 * 0x40000020, the init-array runner), DT_INIT_ARRAY 0xc52868 (guest 0x40c52868) and size 0. This test
 * feeds the same tag set through `p2_dynlib_read` and checks the fields it fills.
 */

#include "loader/dynlib.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "init_meta: FAILED: %s (line %d)\n", what, __LINE__);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void put64(uint8_t *at, uint64_t v)
{
    memcpy(at, &v, 8);
}

int main(void)
{
    /* The shape `find_dynamic()` looks for, then the measured tags. Values are offsets inside the
     * segment; 0x80 is the string table and 0x100 the symbol table, both inside this blob. */
    uint8_t blob[0x200];
    memset(blob, 0, sizeof(blob));
    const uint64_t strtab = 0x100, symtab = 0x140;
    put64(blob + 0x40, 0x61000035ull);   /* DT_SCE_STRTAB */
    put64(blob + 0x48, strtab);
    put64(blob + 0x50, 0x61000037ull);   /* DT_SCE_STRSZ */
    put64(blob + 0x58, 0x40);
    put64(blob + 0x60, 0x61000039ull);   /* DT_SCE_SYMTAB */
    put64(blob + 0x68, symtab);
    put64(blob + 0x70, 0x6100003full);   /* DT_SCE_SYMTABSZ */
    put64(blob + 0x78, 0x40);
    /* The measured entries, before the terminator as they are in the real table. */
    put64(blob + 0x80, 12ull);           /* DT_INIT, measured value next */
    put64(blob + 0x88, 0x20ull);
    put64(blob + 0x90, 25ull);           /* DT_INIT_ARRAY, measured value next */
    put64(blob + 0x98, 0xc52868ull);
    put64(blob + 0xa0, 27ull);           /* DT_INIT_ARRAYSZ, measured value next */
    put64(blob + 0xa8, 0ull);
    put64(blob + 0xb0, 0ull);            /* DT_NULL terminates the table */

    FILE *f = tmpfile();
    if (!f) {
        fprintf(stderr, "init_meta: no temporary file\n");
        return 1;
    }
    CHECK(fwrite(blob, 1, sizeof(blob), f) == sizeof(blob), "the blob is written");
    CHECK(fseek(f, 0, SEEK_SET) == 0, "and rewound");

    p2_dynlib dl;
    char err[128] = {0};
    CHECK(p2_dynlib_read(f, 0, sizeof(blob), &dl, err, sizeof(err)) == 0,
          "the segment parses (find_dynamic locates the table by its shape)");
    CHECK(dl.init_fn == 0x20ull, "DT_INIT is the measured 0x20");
    CHECK(dl.init_array == 0xc52868ull, "DT_INIT_ARRAY is the measured 0xc52868");
    CHECK(dl.init_array_sz == 0ull, "DT_INIT_ARRAYSZ is the measured 0");
    p2_dynlib_free(&dl);
    fclose(f);

    return g_failures ? 1 : (printf("init_meta: ok\n"), 0);
}
