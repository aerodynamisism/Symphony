#!/usr/bin/env python3
"""Inspect a PS4 game dump for Symphony (Peggle 2 Ps4 Recomp).

Reads sce_sys/param.sfo, the SELF wrapper of eboot.bin and the inner ELF,
and reports the PS4 system libraries the executable names. No decryption
keys are used: a dump produced by a decrypted-PKG tool already carries
plaintext segments, which is what this tool expects.

Usage:
    python3 tools/gameinfo.py "Game/CUSA00743"
    python3 tools/gameinfo.py "Game/CUSA00743" --json > docs/game_report.json
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path

SELF_MAGIC = 0x1D3D154F
SELF_HEADER_SIZE = 32  # magic..pad2
SFO_MAGIC = 0x46535000  # "\0PSF"

# Names the executable refers to. libSce* is the PS4 system surface; libc and
# libkernel are the two modules every Orbis program links.
LIB_RE = re.compile(rb"lib(?:Sce|Kernel|kernel)[A-Za-z0-9_]+")

ELF_NAMES = {0x3E: "x86-64", 0x03: "i386", 0xB7: "AArch64"}
PT_NAMES = {1: "LOAD", 2: "DYNAMIC", 3: "INTERP", 4: "NOTE", 6: "PHDR", 7: "TLS"}


def parse_sfo(path: Path) -> dict[str, str]:
    """Parse a PSF ("param.sfo") file.

    Layout: 20-byte header, index table (one 14-byte entry per key), then the
    key-name table and the value table the header points at.
    """
    blob = path.read_bytes()
    magic, _, key_off, data_off, count = struct.unpack_from("<IIIII", blob, 0)
    if magic != SFO_MAGIC:
        raise ValueError(f"{path}: not a PSF file (magic {magic:#x})")
    fields: dict[str, str] = {}
    for i in range(count):
        # entries are 14 bytes of fields padded to 16
        key_at, fmt, length, _, value = struct.unpack_from("<HHIII", blob, 20 + i * 16)
        key_start = key_off + key_at
        key = blob[key_start : blob.index(b"\0", key_start)].decode("utf-8", "replace")
        raw = blob[data_off + value : data_off + value + length]
        if fmt == 0x0404 and len(raw) == 4:
            fields[key] = str(struct.unpack("<I", raw)[0])
            continue
        fields[key] = raw.rstrip(b"\0").decode("utf-8", "replace")
    return fields


def read_self(path: Path) -> tuple[dict, int]:
    """Return the SELF header and the offset of the inner ELF header."""
    with path.open("rb") as fh:
        head = fh.read(64 * 1024)
    magic, = struct.unpack_from("<I", head, 0)
    if magic != SELF_MAGIC:
        # Some dumps are already a plain ELF.
        if head[:4] == b"\x7fELF":
            return {"self": False}, 0
        raise ValueError(f"{path}: neither SELF nor ELF")
    version, mode, endian, attr = head[4], head[5], head[6], head[7]
    key_type, = struct.unpack_from("<I", head, 8)
    header_len, meta_len = struct.unpack_from("<HH", head, 12)
    file_len, = struct.unpack_from("<Q", head, 16)
    num_entries, flags = struct.unpack_from("<HH", head, 24)
    entries = []
    for i in range(num_entries):
        props, offset, file_size, mem_size = struct.unpack_from("<QQQQ", head, SELF_HEADER_SIZE + 32 * i)
        entries.append(
            {
                "id": props & 0xFFFFFFFF,
                "offset": offset,
                "file_size": file_size,
                "mem_size": mem_size,
            }
        )
    elf_off = head.find(b"\x7fELF", 32)
    return (
        {
            "self": True,
            "version": version,
            "mode": mode,
            "endian": endian,
            "attr": attr,
            "key_type": key_type,
            "header_len": header_len,
            "meta_len": meta_len,
            "file_len": file_len,
            "num_entries": num_entries,
            "flags": flags,
            "entries": entries,
            "elf_offset": elf_off,
        },
        elf_off,
    )


def read_elf(path: Path, base: int) -> dict:
    """Read the ELF64 header and program headers that start at `base`."""
    with path.open("rb") as fh:
        fh.seek(base)
        eh = fh.read(64)
    if eh[:4] != b"\x7fELF":
        raise ValueError("no ELF header at the expected offset")
    (e_type, e_machine, _, entry, phoff, shoff, _, _, phentsize, phnum) = struct.unpack_from(
        "<HHIQQQIHHH", eh, 16
    )
    segments = []
    with path.open("rb") as fh:
        for i in range(phnum):
            fh.seek(base + phoff + i * phentsize)
            p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, p_align = struct.unpack(
                "<IIQQQQQQ", fh.read(56)
            )
            segments.append(
                {
                    "type": PT_NAMES.get(p_type, hex(p_type)),
                    "flags": p_flags,
                    "offset": p_offset,
                    "vaddr": p_vaddr,
                    "filesz": p_filesz,
                    "memsz": p_memsz,
                    "align": p_align,
                }
            )
    return {
        "base_offset": base,
        "type": e_type,
        "machine": ELF_NAMES.get(e_machine, hex(e_machine)),
        "entry": entry,
        "phoff": phoff,
        "shoff": shoff,
        "phnum": phnum,
        "segments": segments,
    }


def segment_sources(self_info: dict, elf: dict) -> list[dict]:
    """Locate each PT_LOAD's bytes inside the container.

    A SELF does not keep the ELF's file layout: segment data follows the
    container's per-segment block tables, so p_offset is not a file offset.
    The SELF entry table is authoritative — every PT_LOAD of this executable has
    exactly one entry carrying its byte count. Checked against the dump: the
    first LOAD (0xc02940 bytes) begins at 0x67f0 and the entry point 0x364510
    disassembles there as a function prologue.
    """
    entries = self_info.get("entries", []) if self_info.get("self") else []
    out = []
    for seg in elf["segments"]:
        if seg["type"] != "LOAD" or seg["filesz"] == 0:
            continue
        matches = [e for e in entries if e["file_size"] == seg["filesz"]]
        if len(matches) == 1:
            offset, confidence = matches[0]["offset"], "self-entry"
        else:
            offset, confidence = self_info.get("elf_offset", 0) + seg["offset"], "p_offset-fallback"
        out.append(
            {
                "vaddr": seg["vaddr"],
                "mem_size": seg["memsz"],
                "file_size": seg["filesz"],
                "container_offset": offset,
                "confidence": confidence,
            }
        )
    return out


def scan_libraries(path: Path) -> list[str]:
    """Collect the PS4 library names the executable mentions."""
    blob = path.read_bytes()
    names = {m.group(0).decode() for m in LIB_RE.finditer(blob)}
    return sorted(names)


def scan_rsb(path: Path) -> dict:
    """Header facts of a PopCap RSB (Sexy resource bundle)."""
    with path.open("rb") as fh:
        head = fh.read(64)
    if head[:4] != b"1bsr":
        return {"path": path.name, "magic": head[:4].hex(), "recognised": False}
    version, = struct.unpack_from("<I", head, 4)
    return {
        "path": path.name,
        "recognised": True,
        "format": "PopCap RSB",
        "version": version,
        "size": path.stat().st_size,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("game_dir", type=Path, help="extracted game folder, e.g. Game/CUSA00743")
    ap.add_argument("--json", action="store_true", help="emit machine-readable output")
    args = ap.parse_args()

    game = args.game_dir
    report: dict = {"game_dir": str(game)}

    sfo_path = game / "sce_sys" / "param.sfo"
    if sfo_path.exists():
        report["param_sfo"] = parse_sfo(sfo_path)

    eboot = game / "eboot.bin"
    if eboot.exists():
        self_header, elf_off = read_self(eboot)
        report["self"] = self_header
        report["elf"] = read_elf(eboot, elf_off)
        report["libraries"] = scan_libraries(eboot)

    rsb = game / "game_data" / "main.rsb"
    if rsb.exists():
        report["rsb"] = scan_rsb(rsb)

    if args.json:
        json.dump(report, sys.stdout, indent=2)
        sys.stdout.write("\n")
        return 0

    sfo = report.get("param_sfo", {})
    if sfo:
        print("param.sfo")
        for key in ("TITLE", "TITLE_ID", "APP_VER", "VERSION", "CATEGORY", "CONTENT_ID", "SYSTEM_VER"):
            if key in sfo:
                print(f"  {key:<12} {sfo[key]}")

    sh = report.get("self")
    if sh and sh.get("self"):
        print("eboot.bin (SELF)")
        print(f"  header        v{sh['version']} mode={sh['mode']} attr={sh['attr']:#x} key_type={sh['key_type']:#x}")
        print(f"  header_len    {sh['header_len']} bytes, meta {sh['meta_len']} bytes")
        print(f"  entries       {sh['num_entries']}, inner ELF at {sh['elf_offset']:#x}")
    elf = report.get("elf")
    if elf:
        print("eboot.bin (ELF)")
        print(f"  machine       {elf['machine']}, {elf['phnum']} program headers")
        print(f"  entry         {elf['entry']:#x}")
        for seg in elf["segments"]:
            print(
                f"  {seg['type']:<8} off={seg['offset']:#010x} vaddr={seg['vaddr']:#010x} "
                f"filesz={seg['filesz']:#x} memsz={seg['memsz']:#x}"
            )
    libs = report.get("libraries") or []
    if libs:
        print(f"PS4 libraries named by the executable ({len(libs)})")
        for name in libs:
            print(f"  {name}")

    rsb_info = report.get("rsb")
    if rsb_info:
        if rsb_info.get("recognised"):
            print(f"game_data/main.rsb: {rsb_info['format']} v{rsb_info['version']}, {rsb_info['size'] / 2**30:.2f} GiB")
        else:
            print(f"game_data/main.rsb: unrecognised header {rsb_info['magic']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
