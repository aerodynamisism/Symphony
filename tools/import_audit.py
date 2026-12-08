#!/usr/bin/env python3
"""Compare the guest image's import table with the runtime's export tables.

A registration under the wrong NID is invisible until the guest calls that import:
the call then answers 0, and nothing in the boot log says the implementation exists
under a different number. This tool reads the image's own dynamic symbols - the
same SCE tags ``loader/dynlib.c`` parses - and reports three things:

* every imported (library, NID) pair the runtime does not register;
* every import whose *name* the runtime registers under a different NID, which is
  how the five GNM typos and the ``strtol``/``_Stoul`` collision were found;
* the name of each unimplemented import, resolved from fpPS4's ``ps4libdoc.pas``
  when that checkout is present (``--refs``).

Read-only, standard library only, and it reads the user's own dump: nothing is
written, no game bytes are copied out.

    python3 tools/import_audit.py CUSA00743
    python3 tools/import_audit.py CUSA00743 --refs third_party/refs --json
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import gameinfo  # noqa: E402  (the SELF/segment reader the other tools share)

# Sony's SCE dynamic tags, the ones dynlib.c reads (docs/GAME_FILES.md).
DT_SCE_IMPORT_LIB = 0x61000015
DT_SCE_JMPREL = 0x61000029
DT_SCE_PLTRELSZ = 0x6100002D
DT_SCE_STRTAB = 0x61000035
DT_SCE_SYMTAB = 0x61000039
DT_SCE_SYMENT = 0x6100003B
DT_SCE_SYMTABSZ = 0x6100003F

# The library-index alphabet and the hash alphabet differ in one character; both
# are transcribed from dynlib.c, which is what the loader actually decodes with.
LIB_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
HASH_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"


def read_self_entries(eboot: pathlib.Path) -> list[dict]:
    """The SELF entry table, through the reader ``tools/gameinfo.py`` already uses."""
    self_info, _ = gameinfo.read_self(eboot)
    return [entry for entry in self_info.get("entries", []) if entry.get("file_size")]


def find_dynlib(eboot: pathlib.Path, entries: list[dict]) -> bytes:
    """The one segment that carries the SCE dynamic table.

    The loader does not trust PT_DYNAMIC either; it looks for the STRTAB/STRSZ +
    SYMTAB/SYMTABSZ signature and requires both values to be inside the segment.
    Same rule here, so this tool and the runtime read the same bytes.
    """
    data = eboot.read_bytes()
    for entry in entries:
        blob = data[entry["offset"] : entry["offset"] + entry["file_size"]]
        for at in range(0, len(blob) - 80, 8):
            if (
                struct.unpack_from("<Q", blob, at)[0] == DT_SCE_STRTAB
                and struct.unpack_from("<Q", blob, at + 16)[0] == 0x61000037
                and struct.unpack_from("<Q", blob, at + 32)[0] == DT_SCE_SYMTAB
                and struct.unpack_from("<Q", blob, at + 48)[0] == DT_SCE_SYMTABSZ
                and struct.unpack_from("<Q", blob, at + 8)[0] < len(blob)
                and struct.unpack_from("<Q", blob, at + 40)[0] < len(blob)
            ):
                return blob
    raise SystemExit("no SCE dynamic table found in the dump")


def cstring(blob: bytes, offset: int) -> str:
    end = blob.index(b"\0", offset)
    return blob[offset:end].decode("latin-1")


def decode_nid(text: str) -> int | None:
    """The ten base64 characters are the NID's eight bytes, big-endian."""
    acc = bits = 0
    out = bytearray()
    for char in text:
        at = HASH_ALPHABET.find("/" if char == "-" else char)
        if at < 0:
            return None
        acc = (acc << 6) | at
        bits += 6
        if bits >= 8:
            bits -= 8
            out.append((acc >> bits) & 0xFF)
        if len(out) == 8:
            break
    if len(out) < 8:
        return None
    value = 0
    for byte in out:
        value = (value << 8) | byte
    return value


def imports_of(blob: bytes) -> list[tuple[str, int]]:
    """Every (library, NID) the image's PLT relocations name."""
    signature = None
    for at in range(0, len(blob) - 80, 8):
        if (
            struct.unpack_from("<Q", blob, at)[0] == DT_SCE_STRTAB
            and struct.unpack_from("<Q", blob, at + 16)[0] == 0x61000037
            and struct.unpack_from("<Q", blob, at + 32)[0] == DT_SCE_SYMTAB
        ):
            signature = at
            break
    if signature is None:
        raise SystemExit("dynamic table vanished between two scans")
    tags: dict[int, int] = {}
    libraries: dict[int, int] = {}
    for k in range(512):
        at = signature + k * 16
        tag, value = struct.unpack_from("<QQ", blob, at)
        if tag == 0:
            break
        if tag == DT_SCE_IMPORT_LIB:
            libraries[(value >> 48) & 0xFFFF] = value & 0xFFFFFFFF
        tags.setdefault(tag, value)
    strtab, symtab = tags[DT_SCE_STRTAB], tags[DT_SCE_SYMTAB]
    syment = tags.get(DT_SCE_SYMENT, 24)
    jmprel, jmprelsz = tags[DT_SCE_JMPREL], tags[DT_SCE_PLTRELSZ]
    out = []
    for index in range(jmprelsz // 24):
        sym = struct.unpack_from("<Q", blob, jmprel + index * 24 + 8)[0] >> 32
        record = cstring(blob, strtab + struct.unpack_from("<I", blob, symtab + sym * syment)[0])
        fields = record.split("#")
        nid = decode_nid(fields[0])
        library = "?"
        if len(fields) > 1 and fields[1]:
            at = LIB_ALPHABET.find(fields[1][0])
            if at in libraries:
                library = cstring(blob, strtab + libraries[at])
        if nid is not None:
            out.append((library, nid))
    return out


def runtime_exports(modules: pathlib.Path) -> tuple[set[tuple[str, int]], dict]:
    """The (library, NID) pairs the runtime registers, plus a name index."""
    registered: set[tuple[str, int]] = set()
    by_name: dict[tuple[str, str], int] = {}
    # A name field can carry a comment in parentheses (libajm.c does it to record the
    # NID an entry was named from), so the name is any quoted text and the trailing
    # " (0x...)" is dropped before indexing it.
    pattern = re.compile(r'\{\s*"([A-Za-z0-9_.]+)"\s*,\s*0x([0-9A-Fa-f]{16})\s*ull?\s*,\s*"([^"]*)"')
    for source in sorted(modules.glob("*.c")):
        for match in pattern.finditer(source.read_text(errors="ignore")):
            library, nid = match.group(1), int(match.group(2), 16)
            name = re.sub(r"\s*\(0x[0-9A-Fa-f]+\)$", "", match.group(3)).strip()
            registered.add((library, nid))
            by_name[(library, name)] = nid
    return registered, by_name


def libdoc_names(refs: pathlib.Path) -> dict[int, str]:
    path = refs / "fpPS4" / "ps4libdoc.pas"
    if not path.exists():
        return {}
    text = path.read_text(encoding="latin-1", errors="ignore")
    return {
        int(m.group(1), 16): m.group(2)
        for m in re.finditer(r"\(i:\$([0-9A-F]{16});n:'(.*?)'\)", text)
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dump", type=pathlib.Path, help="the dump folder, e.g. Game/CUSA00743")
    ap.add_argument("--eboot", default="eboot.bin", help="executable inside the dump")
    ap.add_argument("--modules", type=pathlib.Path, default=pathlib.Path("src/runtime/modules"))
    ap.add_argument("--refs", type=pathlib.Path, default=pathlib.Path("third_party/refs"))
    ap.add_argument("--json", action="store_true", help="one object, for a report")
    args = ap.parse_args()

    eboot = args.dump / args.eboot
    if not eboot.exists():
        print(f"{eboot}: no such file (bring your own dump)", file=sys.stderr)
        return 2
    blob = find_dynlib(eboot, read_self_entries(eboot))
    imports = imports_of(blob)
    registered, by_name = runtime_exports(args.modules)
    names = libdoc_names(args.refs)

    missing = [(lib, nid, names.get(nid, "?")) for lib, nid in imports if (lib, nid) not in registered]
    wrong_nid = []
    for lib, nid, name in missing:
        have = by_name.get((lib, name))
        if have is not None and have != nid:
            wrong_nid.append(
                {"library": lib, "name": name, "imported": f"0x{nid:016X}", "registered": f"0x{have:016X}"}
            )

    if args.json:
        json.dump(
            {
                "imports": len(imports),
                "registered": len(imports) - len(missing),
                "unimplemented": len(missing),
                "wrong_nid": wrong_nid,
                "missing": [
                    {"library": lib, "nid": f"0x{nid:016X}", "name": name}
                    for lib, nid, name in sorted(missing, key=lambda row: (row[0], row[2]))
                ],
            },
            sys.stdout,
            indent=1,
        )
        sys.stdout.write("\n")
        return 0

    print(f"imports {len(imports)}, registered {len(imports) - len(missing)}, unimplemented {len(missing)}")
    if wrong_nid:
        print(f"\nregistered under a different NID ({len(wrong_nid)}):")
        for row in wrong_nid:
            print(f"  {row['library']:12s} {row['name']:42s} import {row['imported']} registered {row['registered']}")
    print("\nunimplemented, by library:")
    counts: dict[str, int] = {}
    for lib, _, _ in missing:
        counts[lib] = counts.get(lib, 0) + 1
    for lib, count in sorted(counts.items()):
        print(f"  {lib:22s} {count}")
    print("\nunimplemented, named:")
    for lib, nid, name in sorted(missing, key=lambda row: (row[0], row[2])):
        print(f"  {lib:22s} 0x{nid:016X} {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
