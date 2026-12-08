#include "loader/self.h"

#include <string.h>

#define SELF_HEADER_BYTES 32u /* magic .. pad2 */
#define SELF_ENTRY_BYTES 32u  /* props, offset, file size, mem size */
#define SELF_SCAN_BYTES (64u * 1024u) /* the inner ELF header sits early */

static void set_err(char *err, size_t err_len, const char *what)
{
    if (err && err_len)
        snprintf(err, err_len, "%s", what);
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

int p2_self_read(FILE *file, p2_self_info *out, char *err, size_t err_len)
{
    unsigned char head[SELF_SCAN_BYTES];
    size_t got;

    if (!file || !out) {
        set_err(err, err_len, "no file");
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (fseek(file, 0, SEEK_END) != 0) {
        set_err(err, err_len, "cannot seek");
        return -1;
    }
    long total = ftell(file);
    if (total <= 0) {
        set_err(err, err_len, "cannot size file");
        return -1;
    }
    out->file_len = (uint64_t)total;

    if (fseek(file, 0, SEEK_SET) != 0) {
        set_err(err, err_len, "cannot rewind");
        return -1;
    }
    got = fread(head, 1, sizeof(head), file);
    if (got < SELF_HEADER_BYTES) {
        set_err(err, err_len, "file shorter than a SELF header");
        return -1;
    }

    if (rd32(head) != P2_SELF_MAGIC) {
        if (memcmp(head, "\x7f" "ELF", 4) == 0) {
            out->is_self = 0;
            out->elf_offset = 0;
            return 0;
        }
        set_err(err, err_len, "neither SELF nor ELF");
        return -1;
    }

    out->is_self = 1;
    out->version = head[4];
    out->mode = head[5];
    out->endian = head[6];
    out->attr = head[7];
    out->key_type = rd32(head + 8);
    out->header_len = rd16(head + 12);
    out->meta_len = rd16(head + 14);
    /* file_len at 16, entry_count at 24, flags at 26 */
    uint16_t count = rd16(head + 24);
    if (count > P2_SELF_MAX_ENTRIES) {
        set_err(err, err_len, "too many SELF entries");
        return -1;
    }
    out->entry_count = count;

    for (uint16_t i = 0; i < count; i++) {
        const unsigned char *e = head + SELF_HEADER_BYTES + (size_t)i * SELF_ENTRY_BYTES;
        out->entries[i].id = rd32(e); /* low word of the properties */
        out->entries[i].offset = rd64(e + 8);
        out->entries[i].file_size = rd64(e + 16);
        out->entries[i].mem_size = rd64(e + 24);
    }

    /* The inner ELF header follows the container header; scan for it rather than
     * hard-coding a layout Sony is free to change. */
    for (size_t i = SELF_HEADER_BYTES; i + 4 <= got; i++) {
        if (memcmp(head + i, "\x7f" "ELF", 4) == 0) {
            out->elf_offset = i;
            return 0;
        }
    }
    set_err(err, err_len, "inner ELF header not found");
    return -1;
}
