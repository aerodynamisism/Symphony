#!/usr/bin/env python3
"""Unwrap a PS4 SELF (eboot.bin) into a plain ELF64 that Ghidra can import.

The container rules are the ones this project already uses and has measured, not a
second reading of the format:

* `src/loader/self.c` `p2_self_read()` -- 32-byte header (magic 0x1D3D154F, entry
  count at +24), then 32-byte entries holding properties, container offset
  (+8), file size (+16) and memory size (+24), then the inner ELF header somewhere
  after them (scanned, not assumed).
* `src/boot/boot.c` `segment_container_offset()` -- an entry describes program
  header `index` when `(props >> 20) & 0xfff == index`, it carries data when
  `props & 0x800`, and its file size equals that header's. `p_offset` is not
  trusted: Peggle 2's segments are not stored at a fixed distance from guest 0.

The output is a fresh ELF64 with the same entry point, the same program headers in
the same order and the same guest virtual addresses, but with each segment's bytes
copied to a new file offset. Nothing is decrypted: a dumped eboot already carries
plaintext segments (`src/loader/self.h`), which is why the guest runs at all.

Usage:
    python3 tools/self2elf.py Game/CUSA00743/eboot.bin analysis/eboot.elf

`*.elf` is in .gitignore, so a converted image is never committed by accident.
"""

import struct
import sys

SELF_MAGIC = 0x1D3D154F  # the bytes 4F 15 3D 1D read little-endian, the loader's value
SELF_HEADER_BYTES = 32
SELF_ENTRY_BYTES = 32
PT_LOAD = 1

PT_NAMES = {
    0x61000001: "PT_SCE_DYNLIBDATA",
    0x61000004: "PT_SCE_RELA",
    0x6100000D: "PT_SCE_COMMENT",
    0x6100000E: "PT_SCE_LIBVERSION",
}


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def pt_name(p_type):
    return PT_NAMES.get(p_type, "PT_LOAD" if p_type == PT_LOAD else "0x%08x" % p_type)


def parse_entries(blob):
    """The SELF entry table: (props, offset, file_size, mem_size)."""
    count = u16(blob, 24)
    out = []
    for i in range(count):
        e = SELF_HEADER_BYTES + i * SELF_ENTRY_BYTES
        props = u64(blob, e)
        out.append((props, u64(blob, e + 8), u64(blob, e + 16), u64(blob, e + 24)))
    return out


def parse_phdrs(blob, elf_off):
    if blob[elf_off:elf_off + 4] != b"\x7fELF":
        raise SystemExit("no inner ELF header at 0x%x" % elf_off)
    if blob[elf_off + 4] != 2:
        raise SystemExit("inner ELF is not 64-bit (EI_CLASS %d)" % blob[elf_off + 4])
    if blob[elf_off + 5] != 1:
        raise SystemExit("inner ELF is not little-endian")
    phoff = u64(blob, elf_off + 0x20)
    phentsize = u16(blob, elf_off + 0x36)
    phnum = u16(blob, elf_off + 0x38)
    phdrs = []
    for i in range(phnum):
        o = elf_off + phoff + i * phentsize
        phdrs.append(
            {
                "index": i,
                "type": u32(blob, o),
                "flags": u32(blob, o + 4),
                "offset": u64(blob, o + 8),
                "vaddr": u64(blob, o + 16),
                "paddr": u64(blob, o + 24),
                "filesz": u64(blob, o + 32),
                "memsz": u64(blob, o + 40),
                "align": u64(blob, o + 48),
            }
        )
    return phdrs


def convert(src, dst):
    blob = open(src, "rb").read()
    if blob[:4] == b"\x7fELF":
        open(dst, "wb").write(blob)
        print("%s is already an ELF (%d bytes); copied unchanged" % (src, len(blob)))
        return

    magic = u32(blob, 0)
    if magic != SELF_MAGIC:
        raise SystemExit("%s: neither SELF (0x%08x) nor ELF" % (src, magic))

    entries = parse_entries(blob)
    elf_off = None
    for i in range(SELF_HEADER_BYTES, min(len(blob), 64 * 1024) - 3):
        if blob[i:i + 4] == b"\x7fELF":
            elf_off = i
            break
    if elf_off is None:
        raise SystemExit("%s: inner ELF header not found" % src)

    phdrs = parse_phdrs(blob, elf_off)
    print("%s: SELF, %d entries, inner ELF at 0x%x, %d program headers"
          % (src, len(entries), elf_off, len(phdrs)))

    # Container offset per program header, by the rule the loader uses: the entry
    # names the header in the top bits of its properties word and must agree on
    # the file size. The inner ELF's own p_offset is the fallback, and each row
    # says which rule placed it.
    data = b""
    out_phdrs = []
    rows = []
    for ph in phdrs:
        at = None
        how = "inner ELF p_offset"
        for props, off, fsz, _msz in entries:
            if (props >> 20) & 0xFFF != ph["index"]:
                continue
            if not props & 0x800:
                continue
            if fsz != ph["filesz"]:
                continue
            at = off
            how = "SELF entry table (props 0x%016x)" % props
            break
        if at is None:
            at = elf_off + ph["offset"]
        # Segments are emitted contiguously, 16-byte aligned like the container.
        while len(data) % 16:
            data += b"\x00"
        new_off = 64 + len(phdrs) * 56 + len(data)
        chunk = blob[at:at + ph["filesz"]]
        if len(chunk) < ph["filesz"]:
            raise SystemExit("%s: %s truncated: %d of %d bytes at 0x%x"
                             % (src, pt_name(ph["type"]), len(chunk), ph["filesz"], at))
        data += chunk
        rows.append((ph["index"], ph["type"], ph["vaddr"], ph["filesz"], ph["memsz"], at, how))
        out_phdrs.append(
            (ph["type"], ph["flags"], new_off, ph["vaddr"], ph["paddr"],
             ph["filesz"], ph["memsz"], ph["align"] or 0x10)
        )

    out = bytearray(blob[elf_off:elf_off + 64])  # the inner ELF header, kept as it is
    struct.pack_into("<Q", out, 0x20, 64)        # e_phoff: straight after the header
    struct.pack_into("<H", out, 0x36, 56)        # e_phentsize
    struct.pack_into("<H", out, 0x38, len(out_phdrs))
    struct.pack_into("<Q", out, 0x28, 0)         # e_shoff: no section headers
    struct.pack_into("<H", out, 0x3A, 0)         # e_shentsize
    struct.pack_into("<H", out, 0x3C, 0)         # e_shnum
    struct.pack_into("<H", out, 0x3E, 0)         # e_shstrndx
    for ph in out_phdrs:
        out += struct.pack("<IIQQQQQQ", *ph)
    out += data

    open(dst, "wb").write(out)
    print("%-4s %-22s %-12s %-10s %-10s %-10s %s"
          % ("ph", "type", "vaddr", "filesz", "memsz", "from", "rule"))
    for index, ptype, vaddr, filesz, memsz, at, how in rows:
        print("%-4d %-22s 0x%-10x 0x%-8x 0x%-8x 0x%-8x %s"
              % (index, pt_name(ptype), vaddr, filesz, memsz, at, how))
    print("wrote %s (%d bytes)" % (dst, len(out)))


def main(argv):
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[-1].strip())
        print("usage: python3 tools/self2elf.py <eboot.bin> <out.elf>")
        return 2
    convert(argv[1], argv[2])
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
