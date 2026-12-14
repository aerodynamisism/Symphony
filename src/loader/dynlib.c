#include "loader/dynlib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sony's dynamic tags; see docs/GAME_FILES.md. */
#define DT_SCE_IMPORT_LIB 0x61000015u
#define DT_SCE_JMPREL 0x61000029u
#define DT_SCE_PLTRELSZ 0x6100002du
#define DT_SCE_RELA 0x6100002fu
#define DT_SCE_RELASZ 0x61000031u
#define DT_SCE_RELAENT 0x61000033u
#define DT_SCE_STRTAB 0x61000035u
#define DT_SCE_STRSZ 0x61000037u
#define DT_SCE_SYMTAB 0x61000039u
#define DT_SCE_SYMENT 0x6100003bu
#define DT_SCE_SYMTABSZ 0x6100003fu

#define R_X86_64_64 1u
#define R_X86_64_GLOB_DAT 6u
#define R_X86_64_JUMP_SLOT 7u
#define R_X86_64_RELATIVE 8u

static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
static const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, 8);
    return v;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

static const char *segment_string(const p2_dynlib *dl, uint64_t off)
{
    if (off >= dl->size)
        return NULL;
    const uint8_t *s = dl->data + off;
    const uint8_t *nul = memchr(s, 0, (size_t)(dl->size - off));
    return nul ? (const char *)s : NULL;
}

/* The dynamic table is not reached through PT_DYNAMIC (its p_offset in this
 * title is not the table), so it is located by its own shape: STRTAB and STRSZ
 * followed by SYMTAB and SYMTABSZ, values all inside the segment. */
static uint64_t find_dynamic(p2_dynlib *dl)
{
    for (uint64_t i = 0; i + 5 * 16 <= dl->size; i += 8) {
        const uint8_t *p = dl->data + i;
        if (rd64(p) != DT_SCE_STRTAB || rd64(p + 16) != DT_SCE_STRSZ ||
            rd64(p + 32) != DT_SCE_SYMTAB || rd64(p + 48) != DT_SCE_SYMTABSZ)
            continue;
        if (rd64(p + 8) >= dl->size || rd64(p + 40) >= dl->size)
            continue;
        return i;
    }
    return 0;
}

int p2_dynlib_read(FILE *file, uint64_t file_base, uint64_t file_size, p2_dynlib *out, char *err,
                   size_t err_len)
{
    memset(out, 0, sizeof(*out));
    if (file_size == 0) {
        snprintf(err, err_len, "the dynlib data segment is empty");
        return -1;
    }
    uint8_t *blob = malloc((size_t)file_size);
    if (!blob) {
        snprintf(err, err_len, "out of memory reading the dynlib data");
        return -1;
    }
    if (fseek(file, (long)file_base, SEEK_SET) != 0 || fread(blob, 1, (size_t)file_size, file) != file_size) {
        snprintf(err, err_len, "cannot read the dynlib data segment");
        free(blob);
        return -1;
    }
    out->data = blob;
    out->size = file_size;

    uint64_t table = find_dynamic(out);
    if (!table) {
        snprintf(err, err_len, "no dynamic table in the dynlib data segment");
        p2_dynlib_free(out);
        return -1;
    }

    for (uint64_t k = 0; table + (k + 1) * 16 <= file_size && k < 512; k++) {
        const uint8_t *p = blob + table + k * 16;
        uint64_t tag = rd64(p), value = rd64(p + 8);
        switch (tag) {
        case 0: k = 512; break;
        case DT_SCE_IMPORT_LIB:
            if (out->import_lib_count < P2_DL_MAX_IMPORT_LIBS) {
                p2_dl_lib *lib = &out->import_libs[out->import_lib_count++];
                lib->id = (uint16_t)((value >> 48) & 0xffffu);
                lib->name_off = (uint32_t)(value & 0xffffffffu);
            }
            break;
        case DT_SCE_JMPREL: out->jmprel = value; break;
        case DT_SCE_PLTRELSZ: out->jmprelsz = value; break;
        case DT_SCE_RELA: out->rela = value; break;
        case DT_SCE_RELASZ: out->relasz = value; break;
        case DT_SCE_RELAENT: out->relaent = value; break;
        case DT_SCE_STRTAB: out->strtab = value; break;
        case DT_SCE_STRSZ: out->strsz = value; break;
        case DT_SCE_SYMTAB: out->symtab = value; break;
        case DT_SCE_SYMENT: out->syment = value; break;
        case DT_SCE_SYMTABSZ: out->symtabsz = value; break;
        case 25: out->init_array = value; break;   /* DT_INIT_ARRAY */
        case 27: out->init_array_sz = value; break; /* DT_INIT_ARRAYSZ */
        case 12: out->init_fn = value; break;      /* DT_INIT */
        default: break;
        }
    }
    if (!out->syment)
        out->syment = 24;
    if (!out->jmpent)
        out->jmpent = 24;
    if (!out->relaent)
        out->relaent = 24;
    if (out->strtab >= file_size || out->symtab >= file_size) {
        snprintf(err, err_len, "dynamic table points outside the dynlib data");
        p2_dynlib_free(out);
        return -1;
    }
    return 0;
}

void p2_dynlib_free(p2_dynlib *dl)
{
    if (!dl)
        return;
    free(dl->data);
    dl->data = NULL;
}

static int base64_first8(const char *text, uint64_t *out)
{
    uint8_t bytes[9];
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *c = text; *c && n < sizeof(bytes); c++) {
        /* The table's alphabet is A-Za-z0-9+- : '-' stands for the '/'
         * standard base64 would use, so a hash containing it parses instead of
         * failing to decode (stub #133, 0x431A8AFC8769BA65, is such a record). */
        const char *at = strchr(kBase64, *c == '-' ? '/' : *c);
        if (!at)
            return -1;
        acc = (acc << 6) | (uint32_t)(at - kBase64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes[n++] = (uint8_t)(acc >> bits);
        }
    }
    if (n < 8)
        return -1;
    /* Big-endian, so the value reads the way every public NID database prints
     * it (0x6F3404C72D7CF592 for bzQExy189ZI, ps4libdoc). Storing the table's
     * byte order here instead would make every NID in a trace look byte-swapped
     * to anyone comparing it with the documentation. */
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = (v << 8) | (uint64_t)bytes[i];
    *out = v;
    return 0;
}

int p2_dynlib_describe_import(const p2_dynlib *dl, unsigned index, char *lib, size_t lib_len,
                              uint64_t *nid, char *nid_text, size_t nid_text_len)
{
    uint64_t off = (uint64_t)index * dl->jmpent;
    if (dl->jmprel + off + dl->jmpent > dl->size || dl->jmprelsz <= off)
        return -1;
    unsigned sym = (unsigned)(rd64(dl->data + dl->jmprel + off + 8) >> 32);
    return p2_dynlib_describe_symbol(dl, sym, lib, lib_len, nid, nid_text, nid_text_len);
}

int p2_dynlib_describe_symbol(const p2_dynlib *dl, unsigned sym, char *lib, size_t lib_len,
                              uint64_t *nid, char *nid_text, size_t nid_text_len)
{
    if (lib && lib_len)
        lib[0] = 0;
    if (nid)
        *nid = 0;
    if (nid_text && nid_text_len)
        nid_text[0] = 0;

    uint64_t sym_off = dl->symtab + (uint64_t)sym * dl->syment;
    if (sym_off + dl->syment > dl->size)
        return -1;
    uint32_t name_off = rd32(dl->data + sym_off);
    const char *record = segment_string(dl, (uint64_t)dl->strtab + name_off);
    if (!record)
        return -1;

    /* "0123456789ab#L#M": the hash is base64, then the library and module
     * indices are one alphabet character each. */
    char hash[16];
    size_t hn = 0;
    while (record[hn] && record[hn] != '#' && hn + 1 < sizeof(hash)) {
        hash[hn] = record[hn];
        hn++;
    }
    hash[hn] = 0;
    if (nid_text && nid_text_len)
        snprintf(nid_text, nid_text_len, "%s", hash);
    if (nid && base64_first8(hash, nid) != 0)
        return -1;

    const char *hash_end = strchr(record, '#');
    if (!hash_end || !hash_end[1])
        return 0;
    const char *alpha_at = strchr(kAlphabet, hash_end[1]);
    if (!alpha_at)
        return 0;
    unsigned lib_index = (unsigned)(alpha_at - kAlphabet);
    for (unsigned i = 0; i < dl->import_lib_count; i++) {
        if (dl->import_libs[i].id != lib_index)
            continue;
        const char *name = segment_string(dl, (uint64_t)dl->strtab + dl->import_libs[i].name_off);
        if (name && lib && lib_len)
            snprintf(lib, lib_len, "%s", name);
        break;
    }
    return 0;
}

static int stub_for_slot(const uint64_t *slots, const uint64_t *stubs, unsigned count, uint64_t slot,
                         uint64_t *stub)
{
    for (unsigned i = 0; i < count; i++) {
        if (slots[i] == slot) {
            *stub = stubs[i];
            return 1;
        }
    }
    return 0;
}

unsigned p2_dynlib_link_got(const p2_dynlib *dl, uint8_t *image, uint64_t span, const uint64_t *slots,
                            const uint64_t *stubs, unsigned count)
{
    const uint64_t host0 = (uint64_t)(uintptr_t)image;
    unsigned linked = 0;
    unsigned plt_count = dl->jmpent ? (unsigned)(dl->jmprelsz / dl->jmpent) : 0;

    /* Phase 1: every PLT slot points at the stub that now carries its index. */
    for (unsigned i = 0; i < plt_count; i++) {
        uint64_t at = dl->jmprel + (uint64_t)i * dl->jmpent;
        if (at + dl->jmpent > dl->size)
            break;
        uint64_t r_offset = rd64(dl->data + at);
        if (r_offset + 8 > span)
            continue;
        uint64_t stub;
        if (stub_for_slot(slots, stubs, count, host0 + r_offset, &stub)) {
            *(uint64_t *)(image + r_offset) = stub;
            linked++;
        }
    }

    /* Phase 2: a slot relocated by GLOB_DAT / R_X86_64_64 for a symbol that also
     * has a PLT entry resolves to the same stub. */
    for (uint64_t off = 0; dl->rela && off + dl->relaent <= dl->relasz; off += dl->relaent) {
        uint64_t at = dl->rela + off;
        if (at + 24 > dl->size)
            break;
        uint64_t r_offset = rd64(dl->data + at);
        uint64_t r_info = rd64(dl->data + at + 8);
        uint32_t type = (uint32_t)(r_info & 0xffffffffu);
        if (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT)
            continue;
        if (r_offset + 8 > span)
            continue;
        uint64_t sym = r_info >> 32;
        for (unsigned i = 0; i < plt_count; i++) {
            uint64_t plat = dl->jmprel + (uint64_t)i * dl->jmpent;
            if (plat + dl->jmpent > dl->size)
                break;
            if ((rd64(dl->data + plat + 8) >> 32) != sym)
                continue;
            uint64_t plt_slot = rd64(dl->data + plat);
            uint64_t stub;
            if (plt_slot + 8 <= span && stub_for_slot(slots, stubs, count, host0 + plt_slot, &stub)) {
                *(uint64_t *)(image + r_offset) = stub;
                linked++;
            }
            break;
        }
    }
    return linked;
}

static unsigned g_zeroed_reports;

unsigned p2_dynlib_apply_rela(const p2_dynlib *dl, uint8_t *image, uint64_t span)
{
    unsigned applied = 0;
    unsigned skipped[0x40] = {0};
    for (uint64_t off = 0; dl->rela && off + dl->relaent <= dl->relasz; off += dl->relaent) {
        uint64_t at = dl->rela + off;
        if (at + 24 > dl->size)
            break;
        const uint8_t *r = dl->data + at;
        uint64_t r_offset = rd64(r);
        uint64_t r_info = rd64(r + 8);
        int64_t r_addend = (int64_t)rd64(r + 16);
        uint32_t type = (uint32_t)(r_info & 0xffffffffu);
        uint64_t sym = r_info >> 32;
        if (r_offset + 8 > span)
            continue;
        uint64_t *slot = (uint64_t *)(image + r_offset);

        uint64_t value = 0;
        int have = 0;
        switch (type) {
        case R_X86_64_RELATIVE:
            value = (uint64_t)(uintptr_t)image + (uint64_t)r_addend;
            have = 1;
            break;
        case R_X86_64_64:
        case R_X86_64_GLOB_DAT: {
            uint64_t sym_off = dl->symtab + sym * dl->syment;
            if (sym && sym_off + dl->syment <= dl->size) {
                const uint8_t *s = dl->data + sym_off;
                uint64_t st_value = rd64(s + 8);
                uint16_t st_shndx;
                memcpy(&st_shndx, s + 6, 2);
                if (st_shndx != 0 && st_value != 0) {
                    value = (uint64_t)(uintptr_t)image + st_value + (uint64_t)r_addend;
                    have = 1;
                }
            }
            if (!have) {
                value = 0; /* an import this runtime has not implemented yet */
                have = 1;
                g_zeroed_reports++;
            }
            break;
        }
        case R_X86_64_JUMP_SLOT:
        default:
            have = 0; /* the import stubs are patched, not reached through the GOT */
            break;
        }
        if (have) {
            *slot = value;
            applied++;
        } else {
            skipped[type & 0x3f]++;
        }
    }
    /* A relocation the loader does not understand leaves the value the linker
     * wrote into the image, which in a biased image is a wrong pointer. Saying
     * which types were skipped is how that gets noticed instead of guessed. */
    unsigned listed = 0;
    for (unsigned t = 0; t < 0x40; t++) {
        if (skipped[t]) {
            fprintf(stderr, "[reloc] %u relocation(s) of type %u left as the linker wrote them\n",
                    skipped[t], t);
            listed++;
        }
    }
    (void)listed;
    if (g_zeroed_reports)
        fprintf(stderr,
                "[reloc] %u data slot(s) hold an import this runtime does not implement; they stay "
                "zero until a call through them is attempted (the trace names those NIDs)\n",
                g_zeroed_reports);
    return applied;
}

int p2_dynlib_plt_slot(const p2_dynlib *dl, unsigned index, uint64_t *r_offset)
{
    if (!dl->jmprel || !dl->jmpent)
        return 0;
    uint64_t off = (uint64_t)index * dl->jmpent;
    if (off + dl->jmpent > dl->jmprelsz || dl->jmprel + off + dl->jmpent > dl->size)
        return 0;
    if (r_offset)
        *r_offset = rd64(dl->data + dl->jmprel + off);
    return 1;
}

unsigned p2_dynlib_rebase_lazy_got(const p2_dynlib *dl, uint8_t *image, uint64_t span,
                                   uint64_t stub_lo, uint64_t stub_hi)
{
    const uint64_t host0 = (uint64_t)(uintptr_t)image;
    unsigned fixed = 0;
    unsigned plt_count = dl->jmpent ? (unsigned)(dl->jmprelsz / dl->jmpent) : 0;
    if (stub_hi <= stub_lo)
        return 0;
    for (unsigned i = 0; i < plt_count; i++) {
        uint64_t at = dl->jmprel + (uint64_t)i * dl->jmpent;
        if (at + dl->jmpent > dl->size)
            break;
        uint64_t r_offset = rd64(dl->data + at);
        if (r_offset + 8 > span)
            continue;
        uint64_t *slot = (uint64_t *)(image + r_offset);
        uint64_t v = *slot;
        if (v < stub_lo || v >= stub_hi)
            continue;
        uint64_t start = stub_lo + ((v - stub_lo) / 16u) * 16u; /* stub boundary */
        *slot = host0 + start;
        fixed++;
    }
    return fixed;
}

/* The STT_* nibble of a dynamic symbol, or 0 when the index is past the table. */
static unsigned symbol_type(const p2_dynlib *dl, uint64_t sym)
{
    uint64_t ent = dl->syment ? dl->syment : 24;
    uint64_t off = dl->symtab + sym * ent;
    if (!dl->symtab || off + ent > dl->size)
        return 0;
    return (unsigned)(dl->data[off + 4] & 0xf); /* st_info's low nibble */
}

unsigned p2_dynlib_apply_data_slots(const p2_dynlib *dl, uint8_t *image, uint64_t span,
                                    p2_dynlib_data_lookup lookup, unsigned *unresolved)
{
    unsigned resolved = 0, missed = 0, named_host = 0;
    unsigned named[64], named_count = 0;
    if (unresolved)
        *unresolved = 0;
    if (!dl->rela || !lookup)
        return 0;
    for (uint64_t off = 0; off + dl->relaent <= dl->relasz; off += dl->relaent) {
        uint64_t at = dl->rela + off;
        if (at + 24 > dl->size)
            break;
        const uint8_t *r = dl->data + at;
        uint64_t r_offset = rd64(r);
        uint64_t r_info = rd64(r + 8);
        int64_t r_addend = (int64_t)rd64(r + 16);
        uint32_t type = (uint32_t)(r_info & 0xffffffffu);
        if (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT)
            continue;
        uint64_t sym = r_info >> 32;
        unsigned styp = symbol_type(dl, sym);
        /* Only an object (STT_OBJECT) or TLS slot is an address. A function slot
         * is what the stub pass is for, and a TLS symbol has no address at all
         * until its module is loaded, so neither is written here. */
        if (styp != 1)
            continue;
        if (r_offset + 8 > span)
            continue;
        char lib[64] = "?", nid_text[32] = "?";
        uint64_t nid = 0;
        if (p2_dynlib_describe_symbol(dl, (unsigned)sym, lib, sizeof(lib), &nid, nid_text,
                                      sizeof(nid_text)) != 0)
            continue;
        uint64_t address = 0;
        if (lookup(lib, nid, &address) && address) {
            /* ELF64 R_X86_64_64 is S + A. The addend is not decoration: every C++ RTTI
             * vptr in this image is relocated with A = 0x10, the Itanium address point
             * (`_ZTV...` + 16), and the guest never adds it itself. Writing the bare
             * symbol address there put each type_info's vptr 16 bytes before its vtable,
             * so the host `__dynamic_cast` dispatched through the vtable's typeinfo word
             * and faulted (measured 2026-12-13 (jr): `src_type` 0x40c26f00, `dst_type`
             * 0x40c23320, host `__do_upcast` read 0x6). GLOB_DAT is S by the ABI and its
             * addend is not applied. */
            const uint64_t value =
                address + (type == R_X86_64_64 ? (uint64_t)r_addend : 0ull);
            *(uint64_t *)(image + r_offset) = value;
            resolved++;
            /* A data import that resolves outside the guest image is a *host* object: the port's own
             * C object, handed to guest code, which will read it and call through it as if it lived
             * in the guest. Name the first few, with the guest slot that holds them, so a host object
             * that the guest later treats as a guest one is in the log instead of in a fault. */
            if ((value < 0x40000000ull || value >= 0x40000000ull + span) && named_host < 4000) {
                fprintf(stderr,
                        "[reloc] data import %s 0x%016llx (%s) -> host object 0x%llx (+0x%llx) at "
                        "guest slot 0x%llx\n",
                        lib, (unsigned long long)nid, nid_text, (unsigned long long)address,
                        (unsigned long long)(value - address),
                        (unsigned long long)(0x40000000ull + r_offset));
                named_host++;
            }
            continue;
        }
        missed++;
        int seen = 0;
        for (unsigned i = 0; i < named_count; i++)
            if (named[i] == (unsigned)sym)
                seen = 1;
        if (seen || named_count >= 64)
            continue;
        named[named_count++] = (unsigned)sym;
        fprintf(stderr,
                "[reloc] data import %s 0x%016llx (%s) is not implemented: its slot keeps a call "
                "thunk, which only a call through the slot survives\n",
                lib, (unsigned long long)nid, nid_text);
    }
    if (unresolved)
        *unresolved = missed;
    return resolved;
}

unsigned p2_dynlib_patch_got(p2_dynlib *dl, uint8_t *image, uint64_t span, uint8_t *area,
                             size_t area_size, uint64_t dispatcher)
{
    unsigned filled = 0;
    size_t used = 0;
    for (uint64_t off = 0; dl->rela && off + dl->relaent <= dl->relasz; off += dl->relaent) {
        uint64_t at = dl->rela + off;
        if (at + 24 > dl->size)
            break;
        uint64_t r_offset = rd64(dl->data + at);
        uint64_t r_info = rd64(dl->data + at + 8);
        uint32_t type = (uint32_t)(r_info & 0xffffffffu);
        if (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT)
            continue;
        if (r_offset + 8 > span)
            continue;
        uint64_t *slot = (uint64_t *)(image + r_offset);
        if (*slot != 0)
            continue; /* linked to a stub already, or a real object address */
        if (used + 16 > area_size)
            break;
        uint8_t *stub = area + used;
        uint32_t tag = 0x80000000u | (uint32_t)(r_info >> 32);
        stub[0] = 0xb8; /* mov eax, tag */
        memcpy(stub + 1, &tag, 4);
        stub[5] = 0xe9; /* jmp dispatcher */
        int32_t rel = (int32_t)((int64_t)dispatcher - (int64_t)((uint64_t)(uintptr_t)stub + 10));
        memcpy(stub + 6, &rel, 4);
        memset(stub + 10, 0x90, 6);
        *slot = (uint64_t)(uintptr_t)stub;
        used += 16;
        filled++;
    }
    return filled;
}

/* Which guest slots point at a given code or data address?
 *
 * A function with no `call` in the flat disassembly is reached only through a pointer, and the
 * pointer is written by a relocation, not by a store. Scanning the RELA table for that addend says
 * which slot holds the address, so the consumer of the table can be found by looking at the slot's
 * owner instead of guessing. `slots` receives the guest addresses (image base + r_offset) of up to
 * `cap` slots. Returns the number found. */
unsigned p2_dynlib_find_reference(const p2_dynlib *dl, uint64_t image_base, uint64_t target,
                                  uint64_t *slots, unsigned cap)
{
    unsigned found = 0;
    if (!dl || !dl->rela)
        return 0;
    for (uint64_t off = 0; off + dl->relaent <= dl->relasz; off += dl->relaent) {
        uint64_t at = dl->rela + off;
        if (at + 24 > dl->size)
            break;
        const uint8_t *r = dl->data + at;
        uint64_t r_offset = rd64(r);
        uint64_t r_info = rd64(r + 8);
        uint64_t r_addend = rd64(r + 16);
        if ((uint32_t)(r_info & 0xffffffffu) != R_X86_64_RELATIVE)
            continue;
        if (r_addend != target)
            continue;
        if (found < cap && slots)
            slots[found] = image_base + r_offset;
        found++;
    }
    return found;
}
