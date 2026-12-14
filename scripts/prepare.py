#!/usr/bin/env python3
"""Offline preparation of a Peggle 2 dump for Symphony (Peggle 2 Ps4 Recomp).

The game's executable is linked at address 0 and its data structures carry
absolute guest addresses. Instead of loading the ELF at start-up the way an
emulator would, this step flattens the executable once into a memory image plus
a manifest; the loader then maps that image and jumps into it. Doing it offline
is what keeps the boot path a few hundred lines instead of a kernel.

    python3 scripts/prepare.py Game/CUSA00743 [--out work]

Writes work/game_image.bin and work/image.json. Nothing is decrypted here: the
input must already be a decrypted dump, and the step only copies PT_LOAD ranges
that the file actually contains.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))

from gameinfo import parse_sfo, read_elf, read_self, segment_sources  # noqa: E402

PAGE = 0x1000


def page_align(value: int) -> int:
    return (value + PAGE - 1) & ~(PAGE - 1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("game_dir", type=Path, help="extracted game folder, e.g. Game/CUSA00743")
    ap.add_argument("--out", type=Path, default=REPO / "work", help="output directory (default: work/)")
    args = ap.parse_args()

    eboot_path = args.game_dir / "eboot.bin"
    if not eboot_path.exists():
        print(f"prepare: no eboot.bin in {args.game_dir}", file=sys.stderr)
        return 2

    self_info, elf_offset = read_self(eboot_path)
    elf = read_elf(eboot_path, elf_offset)
    if elf["machine"] != "x86-64":
        print(f"prepare: expected x86-64, got {elf['machine']}", file=sys.stderr)
        return 2

    loads = segment_sources(self_info, elf)
    if not loads:
        print("prepare: no PT_LOAD segment", file=sys.stderr)
        return 2

    image_size = page_align(max(s["vaddr"] + s["mem_size"] for s in loads))
    blob = eboot_path.read_bytes()
    # Container layout: file_offset == guest_vaddr + image_base, where image_base
    # is the container offset of guest 0: the SELF entry that carries PT_LOAD 0's
    # bytes (0x67f0 here). That is the rule the reference loader uses — the entry's
    # properties word indexes the program header, and its size must match that
    # header's p_filesz. See GAME_FILES.md, "Container layout".
    zero_load = next((s for s in loads if s["vaddr"] == 0), None)
    image_base = zero_load["container_offset"] if zero_load else 0
    image = bytearray(image_size)
    for seg in loads:
        src = image_base + seg["vaddr"]
        dst = seg["vaddr"]
        n = min(seg["file_size"], len(blob) - src, image_size - dst)
        if n > 0:
            image[dst : dst + n] = blob[src : src + n]

    args.out.mkdir(parents=True, exist_ok=True)
    image_path = args.out / "game_image.bin"
    image_path.write_bytes(image)

    sfo_path = args.game_dir / "sce_sys" / "param.sfo"
    sfo = parse_sfo(sfo_path) if sfo_path.exists() else {}
    manifest = {
        "title_id": sfo.get("TITLE_ID", ""),
        "app_ver": sfo.get("APP_VER", ""),
        "content_id": sfo.get("CONTENT_ID", ""),
        "entry": elf["entry"],
        "elf_offset": elf_offset,
        "image": image_path.name,
        "image_size": image_size,
        "image_sha256": hashlib.sha256(image).hexdigest(),
        "source_sha256": hashlib.sha256(blob).hexdigest(),
        "segments": loads,
        "image_base": image_base,
        # image_base addresses eboot.bin (the container), not this file: the image
        # below is written flat (dst = vaddr), so guest address == file offset.
        "layout": "image: file_offset == guest_vaddr; eboot.bin: guest_vaddr + image_base",
    }
    (args.out / "image.json").write_text(json.dumps(manifest, indent=2) + "\n")

    print(f"eboot.bin     {eboot_path} ({len(blob)} bytes, sha256 {manifest['source_sha256'][:16]}…)")
    print(f"title         {sfo.get('TITLE', '?')} {manifest['title_id']} app {manifest['app_ver']}")
    print(f"entry         0x{elf['entry']:x}")
    print(f"image base    {image_base:#x} (container offset of guest 0)")
    for seg in loads:
        print(f"  LOAD vaddr=0x{seg['vaddr']:08x} mem=0x{seg['mem_size']:x} file=0x{seg['file_size']:x}")
    print(f"image         {image_path} ({image_size} bytes)")
    print(f"manifest      {args.out / 'image.json'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
